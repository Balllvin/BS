#include "bs_agent.h"
#include <sys/utsname.h>

typedef enum { ST_FREE = 0, ST_TLS_ACCEPT, ST_READ_REQ, ST_WRITE_RESP, ST_PROXY_CONN, ST_PROXY_STREAM } PeerdConnState;
typedef struct {
    int fd, up_fd; BsTlsConn *tls; PeerdConnState st; Buf in_buf, out_buf, up_out, up_hdr;
    uint64_t req_body_rem, tls_dl, last_active_ms; bool close_after_write, up_eof, tls_want_write, up_hdr_done;
} PeerdConn;
typedef struct { uint16_t port; char **models; size_t n_models; } LiveSrv;
typedef struct { char *path, *cwd; uint64_t mtime_ms, size, tick; char id[80]; bool is_sub; } HdrCacheEnt;
typedef struct { uint64_t mtime_ms, size; char *proj, *sid, *fname, *full; } InvCand;

static const uint16_t k_scan_ports[] = { 8098, 8766, 8097, 8199, 8080, 11434, 1234 };
static LiveSrv g_live[32]; static size_t g_n_live = 0, g_n_allowed = 0; static uint16_t g_allowed[64];
static uint64_t g_last_probe_ms = 0, g_htick = 1; static HdrCacheEnt g_hcache[PEERD_CACHE_CAP];
static volatile sig_atomic_t g_stop = 0; static void on_sig(int sig) { (void)sig; g_stop = 1; }
static void queue_resp(PeerdConn *c, int code, const char *reason, const char *ctype, const void *body, size_t blen, bool close_c) {
    buf_printf(&c->out_buf, "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nConnection: %s\r\n\r\n", code, reason, ctype, blen, close_c ? "close" : "keep-alive");
    if (blen > 0) buf_push(&c->out_buf, body, blen);
    c->st = ST_WRITE_RESP; c->close_after_write = close_c;
}
static void queue_err(PeerdConn *c, int code, const char *reason, const char *msg, bool close_c) {
    Buf b; buf_init(&b); buf_puts(&b, "{\"error\":"); bs_jstr(&b, msg); buf_push_c(&b, '}');
    queue_resp(c, code, reason, "application/json", b.data, b.len, close_c); buf_free(&b);
}
static void free_live_servers(void) { for (size_t i = 0; i < g_n_live; i++) { str_list_free(g_live[i].models, g_live[i].n_models); g_live[i].models = NULL; } g_n_live = 0; }
static bool is_port_allowed(uint16_t port) { for (size_t i = 0; i < g_n_allowed; i++) if (g_allowed[i] == port) return true; return false; }
static void add_u16_uniq(uint16_t *arr, size_t *n, uint16_t v) { for (size_t i = 0; i < *n; i++) if (arr[i] == v) return; if (*n < 64) arr[(*n)++] = v; }
static bool parse_loopback_port(const char *url, uint16_t *out_port) {
    if (!url || !is_loopback_url(url)) return false;
    const char *p = strstr(url, "://"); p = p ? p + 3 : url;
    const char *sl = strchr(p, '/'), *rb = (*p == '[') ? strchr(p, ']') : NULL;
    const char *col = rb ? ((rb[1] == ':') ? rb + 1 : NULL) : strchr(p, ':');
    if (col && (!sl || col < sl)) { long v = strtol(col + 1, NULL, 10); if (v > 0 && v <= 65535) { *out_port = (uint16_t)v; return true; } }
    *out_port = !strncmp(url, "https://", 8) ? 443 : 80; return true;
}

static size_t find_hdr_end(const Buf *b, size_t *sep) {
    for (size_t i = 0; i + 1 < b->len; i++) { if (i + 3 < b->len && !memcmp(b->data + i, "\r\n\r\n", 4)) { *sep = 4; return i; } if (!memcmp(b->data + i, "\n\n", 2)) { *sep = 2; return i; } }
    return SIZE_MAX;
}
static void refresh_live_servers(bool force) {
    if (!force && g_last_probe_ms > 0 && now_mono_ms() - g_last_probe_ms < 5000) return;
    uint16_t cands[64]; size_t nc = 0; g_n_allowed = 0;
    for (size_t i = 0; i < sizeof(k_scan_ports) / sizeof(k_scan_ports[0]); i++) add_u16_uniq(cands, &nc, k_scan_ports[i]);
    BsConfig cfg; config_init_defaults(&cfg);
    if (!config_load(&cfg, NULL, false)) for (size_t i = 0; i < cfg.n_providers; i++) {
        uint16_t pp = 0;
        if (!cfg.providers[i].has_tunnel && parse_loopback_port(cfg.providers[i].base_url, &pp)) { add_u16_uniq(cands, &nc, pp); add_u16_uniq(g_allowed, &g_n_allowed, pp); }
    }
    config_free(&cfg);
    int fds[64]; Buf bufs[64]; bool sent[64]; struct pollfd pfds[64];
    for (size_t i = 0; i < nc; i++) { sent[i] = false; buf_init(&bufs[i]); fds[i] = peerd_connect_loopback_nb(cands[i], NULL); }
    for (uint64_t dl = now_mono_ms() + 350;;) {
        nfds_t nf = 0; size_t map[64];
        for (size_t i = 0; i < nc; i++) if (fds[i] >= 0) { pfds[nf] = (struct pollfd){ fds[i], sent[i] ? POLLIN : POLLOUT, 0 }; map[nf++] = i; }
        uint64_t t = now_mono_ms(); if (!nf || t >= dl) break;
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
        size_t sep = 0, hend = find_hdr_end(&bufs[i], &sep);
        if (hend != SIZE_MAX && g_n_live < 32) {
            Arena a; arena_init(&a, 4096); char err[64];
            Json *v = json_parse(&a, bufs[i].data + hend + sep, bufs[i].len - hend - sep, err, sizeof(err));
            Json *arr = v ? json_get(v, "data") : NULL;
            if (arr && arr->kind == J_ARR && arr->u.arr.len > 0) {
                char **mids = calloc(arr->u.arr.len, sizeof(char *)); size_t nm = 0;
                for (size_t k = 0; k < arr->u.arr.len && mids; k++) { const char *id = json_str(arr->u.arr.items[k], "id", ""); if (*id) mids[nm++] = bs_strdup(id); }
                if (nm > 0) { g_live[g_n_live++] = (LiveSrv){ cands[i], mids, nm }; add_u16_uniq(g_allowed, &g_n_allowed, cands[i]); } else free(mids);
            }
            arena_free(&a);
        }
        buf_free(&bufs[i]);
    }
    g_last_probe_ms = now_mono_ms();
}

static void append_servers_json(Buf *out) {
    buf_push_c(out, '[');
    for (size_t i = 0; i < g_n_live; i++) {
        buf_printf(out, "%s{\"port\":%u,\"models\":[", i > 0 ? "," : "", (unsigned)g_live[i].port);
        for (size_t m = 0; m < g_live[i].n_models; m++) { if (m > 0) buf_push_c(out, ','); bs_jstr(out, g_live[i].models[m]); }
        buf_puts(out, "]}");
    }
    buf_push_c(out, ']');
}
static void free_hcache(void) { for (size_t i = 0; i < PEERD_CACHE_CAP; i++) { free(g_hcache[i].path); free(g_hcache[i].cwd); memset(&g_hcache[i], 0, sizeof(g_hcache[i])); } }

static bool cached_hdr(const char *path, uint64_t ms, uint64_t sz, char id_o[80], char *cwd_o, size_t ccap, bool *sub_o) {
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) if (g_hcache[i].path && !strcmp(g_hcache[i].path, path) && g_hcache[i].mtime_ms == ms && g_hcache[i].size == sz) {
        g_hcache[i].tick = ++g_htick; snprintf(id_o, 80, "%s", g_hcache[i].id); snprintf(cwd_o, ccap, "%s", g_hcache[i].cwd ? g_hcache[i].cwd : "");
        *sub_o = g_hcache[i].is_sub; return true;
    }
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    if (session_read_header(path, &a, &hdr) != 0 || !hdr) { arena_free(&a); return false; }
    const char *id = json_str(hdr, "id", ""), *cwd = json_str(hdr, "cwd", ""); if (!*id) { arena_free(&a); return false; }
    const Json *ps = json_get(hdr, "parentSession");
    bool is_sub = !strcmp(json_str(hdr, "origin", ""), "subagent") || (ps && ps->kind != J_NULL);
    size_t slot = 0; uint64_t mt = UINT64_MAX;
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) { if (!g_hcache[i].path) { slot = i; break; } if (g_hcache[i].tick < mt) { mt = g_hcache[i].tick; slot = i; } }
    free(g_hcache[slot].path); free(g_hcache[slot].cwd);
    g_hcache[slot] = (HdrCacheEnt){ bs_strdup(path), bs_strdup(cwd), ms, sz, ++g_htick, {0}, is_sub };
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
static int cmp_cand_desc(const void *a, const void *b) { const InvCand *x = a, *y = b; return (y->mtime_ms > x->mtime_ms) ? 1 : (y->mtime_ms < x->mtime_ms) ? -1 : 0; }

static void handle_inventory(const char *body, size_t blen, Buf *out) {
    Arena a; arena_init(&a, 8192); char err[64], root[PATH_MAX], bfn[64];
    Json *req = blen ? json_parse(&a, body, blen, err, sizeof(err)) : NULL;
    uint64_t since_ms = req ? (uint64_t)json_i64(req, "sinceMs", 0) : 0;
    size_t limit = req ? (size_t)json_i64(req, "limit", 0) : 0; if (!limit) limit = 250;
    bool inc_tmp = req ? json_bool(req, "includeTmp", false) : false;
    const char *f_sid = req ? json_str(req, "sessionId", "") : "", *f_cwd = req ? json_str(req, "remoteCwd", "") : "", *f_proj = req ? json_str(req, "remoteProj", "") : "";
    sessions_root(root, sizeof(root));
    InvCand *cands = NULL; size_t nc = 0, cap = 0; Buf pb, lpath; buf_init(&pb); buf_init(&lpath);
    DIR *rp = opendir(root), *sp; struct dirent *pe, *se;
    while (rp && (pe = readdir(rp))) {
        const char *proj = pe->d_name; if (proj[0] == '.' || (*f_proj && strcmp(proj, f_proj)) || (!inc_tmp && is_temp_project_key(proj))) continue;
        buf_clear(&pb); buf_printf(&pb, "%s/%s", root, proj); if (!(sp = opendir(pb.data))) continue;
        while ((se = readdir(sp))) {
            const char *sid = se->d_name; if (sid[0] == '.' || (*f_sid && strcmp(sid, f_sid) && strncmp(sid, f_sid, strlen(f_sid)))) continue;
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", root, proj, sid);
            struct stat st;
            if (bs_sess_find_best_log(pb.data, &lpath, bfn, sizeof(bfn)) && !stat(lpath.data, &st) &&
                (!since_ms || bs_sess_stat_mtime_ms(&st) >= since_ms)) {
                if (nc == cap) { cap = cap ? cap * 2 : 64; cands = realloc(cands, cap * sizeof(*cands)); }
                cands[nc++] = (InvCand){ bs_sess_stat_mtime_ms(&st), (uint64_t)st.st_size, bs_strdup(proj), bs_strdup(sid), bs_strdup(bfn), bs_strdup(lpath.data) };
            }
        }
        closedir(sp);
    }
    if (rp) closedir(rp);
    buf_free(&lpath);
    if (nc > 1) qsort(cands, nc, sizeof(*cands), cmp_cand_desc);
    BsPaths bp; bs_paths_get(&bp); buf_puts(out, "{\"home\":"); bs_jstr(out, bp.home); buf_puts(out, ",\"items\":[");
    for (size_t i = 0, kept = 0; i < nc; i++) {
        char id[80], cwd[PATH_MAX]; bool is_sub = false;
        if (kept < limit && cached_hdr(cands[i].full, cands[i].mtime_ms, cands[i].size, id, cwd, sizeof(cwd), &is_sub) &&
            !is_sub && (!*f_cwd || !strcmp(cwd, f_cwd))) {
            if (kept++ > 0) buf_push_c(out, ',');
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", cands[i].proj, cands[i].sid, cands[i].fname);
            buf_push_c(out, '{'); bs_jkv_str(out, false, "id", id); bs_jkv_str(out, true, "proj", cands[i].proj);
            bs_jkv_str(out, true, "fileName", cands[i].fname); bs_jkv_str(out, true, "fileRel", pb.data); bs_jkv_str(out, true, "cwd", cwd);
            buf_printf(out, ",\"mtimeMs\":%llu,\"size\":%llu}", (unsigned long long)cands[i].mtime_ms, (unsigned long long)cands[i].size);
        }
        free(cands[i].proj); free(cands[i].sid); free(cands[i].fname); free(cands[i].full);
    }
    free(cands); buf_free(&pb); Json *titles = json_parse_file_obj(&a, bp.session_titles, 4 * 1024 * 1024);
    buf_puts(out, "],\"titles\":"); if (titles) json_write(out, titles); else buf_puts(out, "{}");
    buf_push_c(out, '}'); arena_free(&a);
}

static int handle_pull(const char *body, size_t blen, Buf *out_bin) {
    Arena a; arena_init(&a, 4096); char err[64], root[PATH_MAX];
    Json *req = json_parse(&a, body, blen, err, sizeof(err)), *files = req ? json_get(req, "files") : NULL;
    if (!files || files->kind != J_ARR) { arena_free(&a); return -1; }
    sessions_root(root, sizeof(root)); Buf fdata, full; buf_init(&fdata); buf_init(&full);
    for (size_t i = 0; i < files->u.arr.len; i++) {
        Json *it = files->u.arr.items[i]; char proj[260], sid[80], fname[64]; struct stat st;
        if (!it || it->kind != J_STR || !safe_rel_parts(it->u.str.s, proj, sid, fname)) continue;
        buf_clear(&full); buf_printf(&full, "%s/%s/%s/%s", root, proj, sid, fname);
        if (stat(full.data, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 || (uint64_t)st.st_size > 64ULL * 1024ULL * 1024ULL || out_bin->len + (size_t)st.st_size > PEERD_MAX_BODY || read_file_buf(full.data, 64 * 1024 * 1024, &fdata) != 0) continue;
        uint32_t rl = (uint32_t)strlen(it->u.str.s); uint64_t fl = fdata.len, ms = bs_sess_stat_mtime_ms(&st);
        unsigned char h[20] = { (unsigned char)rl, (unsigned char)(rl >> 8), (unsigned char)(rl >> 16), (unsigned char)(rl >> 24) };
        buf_push(out_bin, h, 4); buf_push(out_bin, it->u.str.s, rl);
        for (int k = 0; k < 8; k++) { h[k] = (unsigned char)(fl >> (k * 8)); h[8 + k] = (unsigned char)(ms >> (k * 8)); }
        buf_push(out_bin, h, 16); buf_push(out_bin, fdata.data, fdata.len); buf_clear(&fdata);
    }
    buf_free(&fdata); buf_free(&full); arena_free(&a); return 0;
}

static int handle_push(const char *body, size_t blen, Buf *out_json) {
    Arena a; arena_init(&a, 16384); char err[64], root[PATH_MAX];
    Json *req = json_parse(&a, body, blen, err, sizeof(err)), *entries = req ? json_get(req, "entries") : NULL;
    if (!entries || entries->kind != J_ARR) { arena_free(&a); return -1; }
    sessions_root(root, sizeof(root)); size_t pushed = 0, merged = 0; Buf raw, ddir, dfile; buf_init(&raw); buf_init(&ddir); buf_init(&dfile);
    for (size_t i = 0; i < entries->u.arr.len; i++) {
        Json *ent = entries->u.arr.items[i]; const char *rel = json_str(ent, "fileRel", ""), *cwd = json_str(ent, "cwd", "");
        const Json *b64j = json_get(ent, "dataB64"); char proj[260], sid[80], fname[64], dp[260];
        if (!safe_rel_parts(rel, proj, sid, fname) || !b64j || b64j->kind != J_STR) continue;
        buf_clear(&raw); if (!b64_decode(b64j->u.str.s, b64j->u.str.len, &raw)) continue;
        if (*cwd) session_project_key(cwd, dp, sizeof(dp)); else snprintf(dp, sizeof(dp), "%s", proj);
        buf_clear(&ddir); buf_printf(&ddir, "%s/%s/%s", root, dp, sid); buf_clear(&dfile); buf_printf(&dfile, "%s/%s", ddir.data, fname);
        if (ensure_dir_p(ddir.data, 0700) != 0 || write_atomic(dfile.data, raw.data, raw.len, 0600) != 0) continue;
        if (*cwd) (void)session_reanchor_cwd(dfile.data, cwd, NULL);
        int64_t ms_raw = json_i64(ent, "mtimeMs", 0); if (ms_raw > 0) (void)set_file_mtime_ms(dfile.data, (uint64_t)ms_raw);
        pushed++;
    }
    buf_free(&raw); buf_free(&ddir); buf_free(&dfile);
    Json *titles = json_get(req, "titles");
    if (titles && titles->kind == J_OBJ) {
        BsPaths bp; bs_paths_get(&bp); Json *ex = json_parse_file_obj(&a, bp.session_titles, 4 * 1024 * 1024);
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
        bs_jstr(out, pc->name); buf_push_c(out, ':');
        Json *pv = pc->raw_json ? json_parse(&a, pc->raw_json, strlen(pc->raw_json), err, sizeof(err)) : NULL;
        if (pv && pv->kind == J_OBJ) {
            Json *ho = json_get(pv, "headers");
            if (ho && ho->kind == J_OBJ) for (size_t h = 0; h < ho->u.obj.len; h++) ho->u.obj.items[h].val = json_new_str(&a, "••••");
            json_write(out, pv);
        } else {
            buf_push_c(out, '{'); if (pc->base_url) bs_jkv_str(out, false, "baseURL", pc->base_url);
            buf_printf(out, "%s\"models\":[", pc->base_url ? "," : "");
            for (size_t m = 0; m < pc->n_models; m++) { if (m) buf_push_c(out, ','); bs_jstr(out, pc->models[m]); }
            buf_push_c(out, ']');
            if (pc->preset) bs_jkv_str(out, true, "preset", pc->preset);
            if (pc->key_env) bs_jkv_str(out, true, "keyEnv", pc->key_env);
            if (pc->api) bs_jkv_str(out, true, "api", pc->api);
            if (pc->no_key) buf_puts(out, ",\"noKey\":true");
            if (pc->n_headers) { buf_puts(out, ",\"headers\":{"); for (size_t h = 0; h < pc->n_headers; h++) { if (h) buf_push_c(out, ','); bs_jstr(out, pc->headers[h].name); buf_puts(out, ":\"••••\""); } buf_push_c(out, '}'); }
            buf_push_c(out, '}');
        }
    }
    buf_puts(out, "},\"openrouterModels\":[");
    for (size_t i = 0; i < cfg.n_openrouter_models; i++) { if (i > 0) buf_push_c(out, ','); bs_jstr(out, cfg.openrouter_models[i]); }
    buf_puts(out, "],\"keys\":{");
    if (with_keys) {
        BsPaths bp; bs_paths_get(&bp); Json *ko = json_parse_file_obj(&a, bp.keys_file, 1024 * 1024); bool ck = false;
        if (ko) for (size_t i = 0; i < ko->u.obj.len; i++) if (ko->u.obj.items[i].val && ko->u.obj.items[i].val->kind == J_STR) { bs_jkv_str(out, ck, ko->u.obj.items[i].key, ko->u.obj.items[i].val->u.str.s); ck = true; }
        for (size_t i = 0; i <= cfg.n_providers; i++) {
            const char *pn = (i == cfg.n_providers) ? "openrouter" : cfg.providers[i].name; if (ko && json_get(ko, pn)) continue;
            char *pk = get_api_key(&cfg, pn); if (pk) { bs_jkv_str(out, ck, pn, pk); ck = true; free(pk); }
        }
    }
    buf_puts(out, "},\"servers\":"); append_servers_json(out); buf_push_c(out, '}'); config_free(&cfg); arena_free(&a);
}

static void dispatch_route(PeerdConn *c, const char *method, const char *target, const char *body, uint64_t cl, bool wc, const char *fp, uint64_t start_ms) {
    char path[1024] = {0}; const char *q = strchr(target, '?');
    size_t plen = q ? (size_t)(q - target) : strlen(target); if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, target, plen); Buf resp; buf_init(&resp);
    if (!strcmp(path, "/v1/status") && !strcmp(method, "GET")) {
        refresh_live_servers(false); struct utsname un = {0}; (void)uname(&un); BsPaths bp; bs_paths_get(&bp);
        buf_puts(&resp, "{\"ok\":true");
        bs_jkv_str(&resp, true, "os", BS_OS_NAME);
        bs_jkv_str(&resp, true, "arch", un.machine[0] ? un.machine : "unknown"); bs_jkv_str(&resp, true, "version", BS_VERSION);
        bs_jkv_str(&resp, true, "home", bp.home); bs_jkv_str(&resp, true, "fingerprint", fp);
        buf_printf(&resp, ",\"uptimeSec\":%llu,\"servers\":", (unsigned long long)((now_mono_ms() - start_ms) / 1000ULL));
        append_servers_json(&resp); buf_push_c(&resp, '}'); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, wc);
    } else if (!strcmp(path, "/v1/sessions/inventory") && !strcmp(method, "POST")) { handle_inventory(body, (size_t)cl, &resp); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, wc); }
    else if (!strcmp(path, "/v1/sessions/pull") && !strcmp(method, "POST")) { if (!handle_pull(body, (size_t)cl, &resp)) queue_resp(c, 200, "OK", "application/octet-stream", resp.data, resp.len, wc); else queue_err(c, 400, "Bad Request", "missing files array", wc); }
    else if (!strcmp(path, "/v1/sessions/push") && !strcmp(method, "POST")) { if (!handle_push(body, (size_t)cl, &resp)) queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, wc); else queue_err(c, 400, "Bad Request", "missing entries array", wc); }
    else if (!strcmp(path, "/v1/import") && !strcmp(method, "POST")) { handle_import(body, (size_t)cl, &resp); queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, wc); }
    else queue_err(c, 404, "Not Found", "not found", wc);
    buf_free(&resp);
}

static void conn_close_slot(PeerdConn *c) {
    if (c->up_fd >= 0) { close(c->up_fd); c->up_fd = -1; }
    if (c->tls) { bs_tls_free(c->tls); c->tls = NULL; }
    if (c->fd >= 0) { close(c->fd); c->fd = -1; }
    buf_free(&c->in_buf); buf_free(&c->out_buf); buf_free(&c->up_out); buf_free(&c->up_hdr); c->st = ST_FREE;
}
static void consume_buf(Buf *b, size_t n) { buf_consume(b, n); if (!b->len && b->cap > 65536) { buf_free(b); buf_init(b); } }
static void proxy_push_up_bytes(PeerdConn *c, const char *data, size_t len) {
    if (c->up_hdr_done) { buf_push(&c->out_buf, data, len); return; }
    buf_push(&c->up_hdr, data, len);
    while (!c->up_hdr_done) {
        size_t sep = 0, hend = find_hdr_end(&c->up_hdr, &sep);
        if (hend == SIZE_MAX) { if (c->up_hdr.len > 65536) { buf_push(&c->out_buf, c->up_hdr.data, c->up_hdr.len); buf_free(&c->up_hdr); c->up_hdr_done = true; } return; }
        const char *p = c->up_hdr.data, *end = p + hend, *eol = memchr(p, '\n', hend), *sp = memchr(p, ' ', hend);
        int st = (sp && sp + 3 < end) ? atoi(sp + 1) : 0;
        if (st >= 100 && st < 200 && st != 101) { buf_push(&c->out_buf, c->up_hdr.data, hend + sep); buf_consume(&c->up_hdr, hend + sep); continue; }
        size_t rl = eol ? (size_t)(eol - p) : hend; if (rl > 0 && p[rl - 1] == '\r') rl--;
        buf_push(&c->out_buf, p, rl); buf_puts(&c->out_buf, "\r\n");
        for (p = eol ? eol + 1 : end; p < end; p = eol ? eol + 1 : end) {
            eol = memchr(p, '\n', (size_t)(end - p)); size_t ll = eol ? (size_t)(eol - p) : (size_t)(end - p);
            if (ll > 0 && p[ll - 1] == '\r') ll--;
            if (!ll || !strncasecmp(p, "connection:", 11) || !strncasecmp(p, "keep-alive:", 11)) continue;
            buf_push(&c->out_buf, p, ll); buf_puts(&c->out_buf, "\r\n");
        }
        buf_puts(&c->out_buf, "Connection: close\r\n\r\n");
        if (hend + sep < c->up_hdr.len) buf_push(&c->out_buf, c->up_hdr.data + hend + sep, c->up_hdr.len - (hend + sep));
        buf_free(&c->up_hdr); c->up_hdr_done = true;
    }
}
static void start_proxy(PeerdConn *c, const char *method, const char *target, const char *hdrs, size_t hlen, size_t boff, uint64_t cl) {
    const char *rest = target + 10, *q = strchr(rest, '?'), *sl = strchr(rest, '/');
    size_t plen = sl && (!q || sl < q) ? (size_t)(sl - rest) : q ? (size_t)(q - rest) : strlen(rest);
    char pb[8] = {0}, *pe = NULL;
    if (!plen || plen > 5) { queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    memcpy(pb, rest, plen); long pv = strtol(pb, &pe, 10);
    if (!pe || *pe || pv <= 0 || pv > 65535) { queue_err(c, 400, "Bad Request", "invalid port", true); return; }
    uint16_t port = (uint16_t)pv; refresh_live_servers(false);
    if (!is_port_allowed(port)) refresh_live_servers(true);
    if (!is_port_allowed(port)) { char msg[96]; snprintf(msg, sizeof(msg), "port %u is not an allowlisted local model server", (unsigned)port); queue_err(c, 403, "Forbidden", msg, true); return; }
    int rc = 0, ufd = peerd_connect_loopback_nb(port, &rc);
    if (ufd < 0) { queue_err(c, 502, "Bad Gateway", "upstream connect failed", true); return; }
    const char *up_path = (sl && (!q || sl < q)) ? sl : "/";
    buf_clear(&c->up_out);
    buf_printf(&c->up_out, "%s %s%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n", method, up_path, (!(sl && (!q || sl < q)) && q) ? q : "", (unsigned)port);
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
    consume_buf(&c->in_buf, boff + take); c->req_body_rem = cl - take; c->up_fd = ufd; c->up_eof = false; c->up_hdr_done = false; buf_clear(&c->up_hdr);
    c->st = (rc == 0) ? ST_PROXY_STREAM : ST_PROXY_CONN;
}

static void try_dispatch(PeerdConn *c, const char *token, const char *fp, uint64_t start_ms) {
    if (c->st != ST_READ_REQ || !c->in_buf.len) return;
    size_t sep = 0, hend = find_hdr_end(&c->in_buf, &sep);
    if (hend == SIZE_MAX) { if (c->in_buf.len > 65536) queue_err(c, 431, "Request Header Fields Too Large", "headers too large", true); return; }
    const char *blk = c->in_buf.data, *eol = memchr(blk, '\n', hend);
    size_t rll = eol ? (size_t)(eol - blk) : hend; if (rll > 0 && blk[rll - 1] == '\r') rll--;
    const char *sp1 = memchr(blk, ' ', rll), *sp2 = sp1 ? memchr(sp1 + 1, ' ', (size_t)(blk + rll - (sp1 + 1))) : NULL;
    if (!sp1 || !sp2) { queue_err(c, 400, "Bad Request", "bad request line", true); return; }
    char method[16] = {0}, target[4096] = {0};
    size_t ml = (size_t)(sp1 - blk), tl = (size_t)(sp2 - (sp1 + 1));
    if (ml >= sizeof(method) || tl >= sizeof(target)) { queue_err(c, 400, "Bad Request", "line too long", true); return; }
    memcpy(method, blk, ml); memcpy(target, sp1 + 1, tl);
    bool authed = false, want_close = (rll >= 8 && !strncmp(sp2 + 1, "HTTP/1.0", 8)), has_cl = false, is_chunked = false; uint64_t cl = 0;
    for (const char *p = eol ? eol + 1 : blk + hend; p < blk + hend; p = eol ? eol + 1 : blk + hend) {
        eol = memchr(p, '\n', (size_t)(blk + hend - p)); size_t ll = eol ? (size_t)(eol - p) : (size_t)(blk + hend - p);
        if (ll > 0 && p[ll - 1] == '\r') ll--;
        if (ll > 14 && !strncasecmp(p, "authorization:", 14)) {
            const char *v = p + 14; size_t vl = ll - 14; while (vl > 0 && (*v == ' ' || *v == '\t')) { v++; vl--; }
            if (vl > 7 && !strncasecmp(v, "Bearer ", 7)) {
                char tok[128] = {0}; size_t kl = vl - 7;
                while (kl > 0 && (v[7 + kl - 1] == ' ' || v[7 + kl - 1] == '\t')) kl--;
                if (kl < sizeof(tok)) { memcpy(tok, v + 7, kl); authed = ct_eq(tok, token); }
            }
        } else if (ll > 15 && !strncasecmp(p, "content-length:", 15)) {
            const char *v = p + 15; size_t vl = ll - 15; while (vl && (*v == ' ' || *v == '\t')) { v++; vl--; } while (vl && (v[vl - 1] == ' ' || v[vl - 1] == '\t')) vl--;
            uint64_t pcl = 0; bool ok = vl > 0;
            for (size_t k = 0; k < vl && ok; k++) { if (!isdigit((unsigned char)v[k]) || pcl > (UINT64_MAX - 9) / 10) ok = false; else pcl = pcl * 10 + (uint64_t)(v[k] - '0'); }
            if (!ok || (has_cl && cl != pcl)) { queue_err(c, 400, "Bad Request", "invalid content-length", true); return; }
            has_cl = true; cl = pcl;
        } else if (ll > 18 && !strncasecmp(p, "transfer-encoding:", 18)) {
            char tb[64] = {0}; size_t tn = (ll - 18 < 63) ? (ll - 18) : 63; memcpy(tb, p + 18, tn);
            if (strcasestr(tb, "chunked")) is_chunked = true;
        } else if (ll > 11 && !strncasecmp(p, "connection:", 11)) {
            char cb[64] = {0}; size_t cn = (ll - 11 < 63) ? (ll - 11) : 63; memcpy(cb, p + 11, cn);
            if (strcasestr(cb, "close")) want_close = true; else if (strcasestr(cb, "keep-alive")) want_close = false;
        }
    }
    if (!authed) { queue_err(c, 401, "Unauthorized", "unauthorized", true); return; }
    if (is_chunked) { queue_err(c, 411, "Length Required", "chunked encoding not supported", true); return; }
    bool is_proxy = !strncmp(target, "/v1/proxy/", 10);
    if (cl > (is_proxy ? PEERD_MAX_PROXY_BODY : PEERD_MAX_BODY)) { queue_err(c, 413, "Payload Too Large", "body too large", true); return; }
    if (is_proxy) { start_proxy(c, method, target, blk, hend, hend + sep, cl); return; }
    if (c->in_buf.len < hend + sep + cl) return;
    dispatch_route(c, method, target, c->in_buf.data + hend + sep, cl, want_close, fp, start_ms);
    consume_buf(&c->in_buf, hend + sep + (size_t)cl);
}

static void step_conn_io(PeerdConn *c, bool is_up, short rev, const char *tok, const char *fp, uint64_t start_ms, char *scratch) {
    if (!is_up) {
        if (rev & (POLLERR | POLLNVAL)) { conn_close_slot(c); return; }
        bool just_accepted = false;
        if (c->st == ST_TLS_ACCEPT) {
            if (rev & POLLHUP) { conn_close_slot(c); return; }
            int step = bs_tls_accept_step(c->tls);
            if (step < 0 || (step != 1 && now_mono_ms() >= c->tls_dl)) { conn_close_slot(c); return; }
            if (step != 1) { c->tls_want_write = (step == 2); return; }
            c->tls_want_write = false; c->last_active_ms = now_mono_ms(); c->st = ST_READ_REQ; just_accepted = true;
        }
        bool want_read = (c->st == ST_READ_REQ) || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536);
        if ((rev & POLLIN) || just_accepted || (want_read && bs_tls_pending(c->tls) > 0)) {
            ssize_t n = bs_tls_read(c->tls, scratch, PEERD_IO_BUF, 0);
            if (n > 0) {
                c->last_active_ms = now_mono_ms();
                if (c->st == ST_READ_REQ) { buf_push(&c->in_buf, scratch, (size_t)n); try_dispatch(c, tok, fp, start_ms); }
                else if (c->st == ST_PROXY_STREAM) { size_t tk = ((uint64_t)n > c->req_body_rem) ? (size_t)c->req_body_rem : (size_t)n; buf_push(&c->up_out, scratch, tk); c->req_body_rem -= tk; }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { if (!c->out_buf.len) { conn_close_slot(c); return; } }
        } else if ((rev & POLLHUP) && !c->out_buf.len) { conn_close_slot(c); return; }
        if (c->st != ST_FREE && (rev & POLLOUT) && c->out_buf.len > 0) {
            size_t ch = (c->out_buf.len > PEERD_IO_BUF) ? PEERD_IO_BUF : c->out_buf.len;
            ssize_t wn = bs_tls_write(c->tls, c->out_buf.data, ch, 0);
            if (wn < 0) { if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) return; conn_close_slot(c); return; }
            c->last_active_ms = now_mono_ms(); consume_buf(&c->out_buf, (size_t)wn);
            if (!c->out_buf.len && c->st == ST_WRITE_RESP) { if (c->close_after_write) conn_close_slot(c); else { c->st = ST_READ_REQ; try_dispatch(c, tok, fp, start_ms); } }
            else if (!c->out_buf.len && c->st == ST_PROXY_STREAM && c->up_eof) conn_close_slot(c);
        }
        return;
    }
    if (c->st == ST_PROXY_CONN && (rev & (POLLOUT | POLLERR | POLLHUP))) {
        int err = 0; socklen_t el = sizeof(err);
        if (getsockopt(c->up_fd, SOL_SOCKET, SO_ERROR, &err, &el) || err) { close(c->up_fd); c->up_fd = -1; queue_err(c, 502, "Bad Gateway", "upstream unreachable", true); return; }
        c->st = ST_PROXY_STREAM; c->last_active_ms = now_mono_ms();
    }
    if (rev & POLLOUT) {
        if (c->st == ST_PROXY_STREAM && c->up_out.len > 0) {
            ssize_t wn = send(c->up_fd, c->up_out.data, c->up_out.len > PEERD_IO_BUF ? PEERD_IO_BUF : c->up_out.len, 0);
            if (wn > 0) { c->last_active_ms = now_mono_ms(); consume_buf(&c->up_out, (size_t)wn); }
            else if (wn < 0 && errno != EAGAIN && errno != EWOULDBLOCK) { close(c->up_fd); c->up_fd = -1; c->up_eof = true; }
        }
    }
    if (c->up_fd >= 0 && (rev & (POLLIN | POLLHUP | POLLERR))) {
        ssize_t rn = recv(c->up_fd, scratch, PEERD_IO_BUF, 0);
        if (rn > 0) { c->last_active_ms = now_mono_ms(); proxy_push_up_bytes(c, scratch, (size_t)rn); }
        else if (!rn || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            if (!c->up_hdr_done && c->up_hdr.len) { buf_push(&c->out_buf, c->up_hdr.data, c->up_hdr.len); buf_free(&c->up_hdr); c->up_hdr_done = true; }
            close(c->up_fd); c->up_fd = -1; c->up_eof = true; if (!c->out_buf.len) conn_close_slot(c);
        }
    }
}
int peerd_run(const char *bind_addr) {
    signal(SIGPIPE, SIG_IGN); signal(SIGINT, on_sig); signal(SIGTERM, on_sig);
    char tok[65], fp[65]; Buf cert, key, disp; buf_init(&cert); buf_init(&key); buf_init(&disp);
    if (peerd_ensure_creds(tok, fp, &cert, &key)) { buf_free(&cert); buf_free(&key); buf_free(&disp); fprintf(stderr, "%s peerd: credential setup failed\n", BS_COMMAND); return 1; }
    BsTlsCtx *tls_ctx = bs_tls_server_ctx_new(cert.data, key.data); buf_free(&cert); buf_free(&key);
    int lfd = tls_ctx ? peerd_bind_listen(bind_addr, &disp) : -1;
    if (!tls_ctx || lfd < 0) { if (tls_ctx) bs_tls_server_ctx_free(tls_ctx); buf_free(&disp); fprintf(stderr, "%s peerd: startup failed\n", BS_COMMAND); return 1; }
    uint64_t start_ms = now_mono_ms(); refresh_live_servers(true);
    fprintf(stderr, "%s peerd v%s listening on https://%s · fingerprint %s\n", BS_COMMAND, BS_VERSION, disp.data, fp); buf_free(&disp);
    PeerdConn conns[PEERD_MAX_CONNS] = {0}; for (int i = 0; i < PEERD_MAX_CONNS; i++) { conns[i].fd = -1; conns[i].up_fd = -1; }
    char scratch[PEERD_IO_BUF];
    while (!g_stop) {
        struct pollfd pfds[1 + PEERD_MAX_CONNS * 2]; int midx[1 + PEERD_MAX_CONNS * 2], is_up[1 + PEERD_MAX_CONNS * 2], poll_to = 500; nfds_t nf = 0;
        uint64_t now = now_mono_ms();
        pfds[nf] = (struct pollfd){ lfd, POLLIN, 0 }; midx[nf] = -1; is_up[nf++] = 0;
        for (int i = 0; i < PEERD_MAX_CONNS; i++) {
            PeerdConn *c = &conns[i]; if (c->st == ST_FREE) continue;
            uint64_t idle_lim = (c->st == ST_PROXY_STREAM) ? 360000ULL : 300000ULL;
            if ((c->st == ST_TLS_ACCEPT && now >= c->tls_dl) || (now >= c->last_active_ms && now - c->last_active_ms >= idle_lim)) { conn_close_slot(c); continue; }
            short ev = (c->st == ST_TLS_ACCEPT) ? (c->tls_want_write ? POLLOUT : POLLIN) : 0;
            if (c->st != ST_TLS_ACCEPT) { if (c->out_buf.len) ev |= POLLOUT; if (c->st == ST_READ_REQ || (c->st == ST_PROXY_STREAM && c->req_body_rem > 0 && c->up_out.len < 65536)) { ev |= POLLIN; if (bs_tls_pending(c->tls) > 0) poll_to = 0; } }
            pfds[nf] = (struct pollfd){ c->fd, ev, 0 }; midx[nf] = i; is_up[nf++] = 0;
            if (c->up_fd >= 0) {
                short uev = (c->st == ST_PROXY_CONN || c->up_out.len > 0) ? POLLOUT : 0;
                if (c->st == ST_PROXY_STREAM && !c->up_eof && c->out_buf.len < 65536) uev |= POLLIN;
                pfds[nf] = (struct pollfd){ c->up_fd, uev, 0 }; midx[nf] = i; is_up[nf++] = 1;
            }
        }
        if (poll(pfds, nf, poll_to) < 0) { if (errno == EINTR) continue; break; }
        if (pfds[0].revents & POLLIN) for (int cfd; (cfd = accept(lfd, NULL, NULL)) >= 0;) {
            int slot = -1;
            for (int i = 0; i < PEERD_MAX_CONNS; i++) if (conns[i].st == ST_FREE) { slot = i; break; }
            if (slot < 0) { close(cfd); continue; }
            net_set_tcp_keepalive(cfd);
            BsTlsConn *tls = bs_tls_server_conn_new(tls_ctx, cfd); if (!tls) { close(cfd); continue; }
            uint64_t tnow = now_mono_ms();
            conns[slot] = (PeerdConn){ .fd = cfd, .up_fd = -1, .tls = tls, .st = ST_TLS_ACCEPT, .tls_dl = tnow + 5000, .last_active_ms = tnow };
        }
        for (nfds_t j = 1; j < nf; j++) if (conns[midx[j]].st != ST_FREE) step_conn_io(&conns[midx[j]], is_up[j] != 0, pfds[j].revents, tok, fp, start_ms, scratch);
    }
    for (int i = 0; i < PEERD_MAX_CONNS; i++) conn_close_slot(&conns[i]);
    close(lfd); bs_tls_server_ctx_free(tls_ctx); free_live_servers(); free_hcache(); return 0;
}
