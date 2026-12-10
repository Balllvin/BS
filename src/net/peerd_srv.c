#include "peerd_int.h"
#include <sys/utsname.h>

static const uint16_t k_scan_ports[] = { 8098, 8766, 8097, 8199, 8080, 11434, 1234 };

typedef struct { uint16_t port; char **models; size_t n_models; } LiveSrv;
typedef struct { char *path, *cwd; uint64_t mtime_ms, size, tick; char id[80]; bool is_sub; } HdrCacheEnt;
typedef struct { uint64_t mtime_ms, size; char *proj, *sid, *fname, *full; } InvCand;

static LiveSrv g_live[32];
static size_t g_n_live = 0, g_n_allowed = 0;
static uint16_t g_allowed[64];
static uint64_t g_last_probe_ms = 0, g_htick = 1;
static HdrCacheEnt g_hcache[PEERD_CACHE_CAP];

static uint64_t stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000ULL + (uint64_t)(st->st_mtimespec.tv_nsec / 1000000ULL);
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000ULL + (uint64_t)(st->st_mtim.tv_nsec / 1000000ULL);
#endif
}

static void buf_jstr(Buf *b, const char *s) {
    buf_push_c(b, '"'); json_escape_append(b, s ? s : "", s ? strlen(s) : 0); buf_push_c(b, '"');
}

static void buf_jkv(Buf *b, bool *c, const char *k, const char *v) {
    if (*c) buf_push_c(b, ',');
    *c = true; buf_jstr(b, k); buf_push_c(b, ':'); buf_jstr(b, v);
}

Json *peerd_read_json_obj(Arena *a, const char *path, size_t max_b) {
    Buf raw; buf_init(&raw); Json *res = NULL;
    if (!read_file_buf(path, max_b, &raw) && raw.len) {
        char err[64]; Json *j = json_parse(a, raw.data, raw.len, err, sizeof(err));
        if (j && j->kind == J_OBJ) res = j;
    }
    buf_free(&raw); return res;
}

void peerd_queue_err(PeerdConn *c, int code, const char *reason, const char *msg, bool close_c) {
    Buf b; buf_init(&b); buf_puts(&b, "{\"error\":"); buf_jstr(&b, msg); buf_push_c(&b, '}');
    peerd_queue_resp(c, code, reason, "application/json", b.data, b.len, close_c);
    buf_free(&b);
}

/* ---------- 5s-Cached Non-Blocking Local Port Probe ---------- */

void peerd_free_live_servers(void) {
    for (size_t i = 0; i < g_n_live; i++) {
        str_list_free(g_live[i].models, g_live[i].n_models);
        g_live[i].models = NULL;
    }
    g_n_live = 0;
}

bool peerd_is_port_allowed(uint16_t port) {
    for (size_t i = 0; i < g_n_allowed; i++) if (g_allowed[i] == port) return true;
    return false;
}

static void add_u16_uniq(uint16_t *arr, size_t *n, uint16_t v) {
    for (size_t i = 0; i < *n; i++) if (arr[i] == v) return;
    if (*n < 64) arr[(*n)++] = v;
}

static bool parse_loopback_port(const char *url, uint16_t *out_port) {
    if (!url || !is_loopback_url(url)) return false;
    const char *p = strstr(url, "://"); p = p ? p + 3 : url;
    const char *col = strchr(p, ':'), *sl = strchr(p, '/');
    if (col && (!sl || col < sl)) {
        long v = strtol(col + 1, NULL, 10);
        if (v > 0 && v <= 65535) { *out_port = (uint16_t)v; return true; }
    }
    *out_port = !strncmp(url, "https://", 8) ? 443 : 80;
    return true;
}

void peerd_refresh_live_servers(bool force) {
    if (!force && g_last_probe_ms > 0 && now_ms() - g_last_probe_ms < 5000) return;
    uint16_t cands[64]; size_t nc = 0; g_n_allowed = 0;
    for (size_t i = 0; i < sizeof(k_scan_ports) / sizeof(k_scan_ports[0]); i++)
        add_u16_uniq(cands, &nc, k_scan_ports[i]);
    BsConfig cfg; config_init_defaults(&cfg);
    if (!config_load(&cfg, NULL, false)) {
        for (size_t i = 0; i < cfg.n_providers; i++) {
            uint16_t pp = 0;
            if (!cfg.providers[i].has_tunnel && parse_loopback_port(cfg.providers[i].base_url, &pp)) {
                add_u16_uniq(cands, &nc, pp); add_u16_uniq(g_allowed, &g_n_allowed, pp);
            }
        }
    }
    config_free(&cfg);

    int fds[64]; Buf bufs[64]; bool sent[64]; struct pollfd pfds[64];
    for (size_t i = 0; i < nc; i++) { sent[i] = false; buf_init(&bufs[i]); fds[i] = peerd_connect_loopback_nb(cands[i], NULL); }
    for (uint64_t dl = now_ms() + 350;;) {
        nfds_t nf = 0; size_t map[64];
        for (size_t i = 0; i < nc; i++) if (fds[i] >= 0) { pfds[nf] = (struct pollfd){ fds[i], sent[i] ? POLLIN : POLLOUT, 0 }; map[nf++] = i; }
        uint64_t t = now_ms(); if (!nf || t >= dl) break;
        int prc = poll(pfds, nf, (int)(dl - t));
        if (prc <= 0) { if (prc < 0 && errno == EINTR) continue; break; }
        for (nfds_t j = 0; j < nf; j++) {
            size_t ix = map[j]; int err = 0; socklen_t el = sizeof(err);
            if (!sent[ix] && (pfds[j].revents & (POLLERR | POLLHUP | POLLNVAL))) { close(fds[ix]); fds[ix] = -1; continue; }
            if (!sent[ix] && (pfds[j].revents & POLLOUT)) {
                if (getsockopt(fds[ix], SOL_SOCKET, SO_ERROR, &err, &el) || err) { close(fds[ix]); fds[ix] = -1; continue; }
                char req[128];
                int rn = snprintf(req, sizeof(req), "GET /v1/models HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nConnection: close\r\n\r\n", (unsigned)cands[ix]);
                (void)send(fds[ix], req, (size_t)rn, 0); sent[ix] = true;
            }
            if (sent[ix] && (pfds[j].revents & (POLLIN | POLLHUP))) {
                char tmp[4096]; ssize_t n = recv(fds[ix], tmp, sizeof(tmp), 0);
                if (n > 0 && bufs[ix].len < 256 * 1024) buf_push(&bufs[ix], tmp, (size_t)n);
                else if (!n || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK)) { close(fds[ix]); fds[ix] = -1; }
            }
        }
    }
    peerd_free_live_servers();
    for (size_t i = 0; i < nc; i++) {
        if (fds[i] >= 0) close(fds[i]);
        const char *b = bufs[i].len ? strstr(bufs[i].data, "\r\n\r\n") : NULL; size_t sep = 4;
        if (!b && bufs[i].len) { b = strstr(bufs[i].data, "\n\n"); sep = 2; }
        if (b && g_n_live < 32) {
            b += sep; Arena a; arena_init(&a, 4096); char err[64];
            Json *v = json_parse(&a, b, bufs[i].len - (size_t)(b - bufs[i].data), err, sizeof(err));
            Json *arr = v ? json_get(v, "data") : NULL;
            if (arr && arr->kind == J_ARR && arr->u.arr.len > 0) {
                char **mids = calloc(arr->u.arr.len, sizeof(char *)); size_t nm = 0;
                for (size_t k = 0; k < arr->u.arr.len && mids; k++) {
                    const char *id = json_str(arr->u.arr.items[k], "id", "");
                    if (*id) mids[nm++] = bs_strdup(id);
                }
                if (nm > 0) { g_live[g_n_live++] = (LiveSrv){ cands[i], mids, nm }; add_u16_uniq(g_allowed, &g_n_allowed, cands[i]); }
                else free(mids);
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

void peerd_free_hcache(void) {
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) {
        free(g_hcache[i].path); free(g_hcache[i].cwd); memset(&g_hcache[i], 0, sizeof(g_hcache[i]));
    }
}

static bool cached_hdr(const char *path, uint64_t ms, uint64_t sz,
                       char id_o[80], char *cwd_o, size_t ccap, bool *sub_o) {
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) {
        if (g_hcache[i].path && !strcmp(g_hcache[i].path, path) &&
            g_hcache[i].mtime_ms == ms && g_hcache[i].size == sz) {
            g_hcache[i].tick = ++g_htick;
            snprintf(id_o, 80, "%s", g_hcache[i].id);
            snprintf(cwd_o, ccap, "%s", g_hcache[i].cwd ? g_hcache[i].cwd : "");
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
    for (size_t i = 0; i < PEERD_CACHE_CAP; i++) {
        if (!g_hcache[i].path) { slot = i; break; }
        if (g_hcache[i].tick < mt) { mt = g_hcache[i].tick; slot = i; }
    }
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
    return !strncmp(fname, "session.v", 9) &&
           ((fl > 15 && !strcmp(fname + fl - 11, ".jsonl.zstd")) || (fl > 10 && !strcmp(fname + fl - 6, ".jsonl")));
}

static int parse_sess_ver(const char *fn) {
    if (!strcmp(fn, "session.jsonl") || !strcmp(fn, "session.jsonl.zstd")) return 0;
    if (!strncmp(fn, "session.v", 9)) {
        char *e = NULL; long v = strtol(fn + 9, &e, 10);
        if (e != fn + 9 && (!strcmp(e, ".jsonl") || !strcmp(e, ".jsonl.zstd"))) return (int)v;
    }
    return -1;
}

static int cmp_cand_desc(const void *a, const void *b) {
    const InvCand *x = a, *y = b;
    return (y->mtime_ms > x->mtime_ms) ? 1 : (y->mtime_ms < x->mtime_ms) ? -1 : 0;
}

static void handle_inventory(const char *body, size_t blen, Buf *out) {
    Arena a; arena_init(&a, 8192); char err[64], root[PATH_MAX];
    Json *req = blen ? json_parse(&a, body, blen, err, sizeof(err)) : NULL;
    uint64_t since_ms = req ? (uint64_t)json_i64(req, "sinceMs", 0) : 0;
    size_t limit = req ? (size_t)json_i64(req, "limit", 0) : 0; if (!limit) limit = 250;
    bool inc_tmp = req ? json_bool(req, "includeTmp", false) : false;
    const char *f_sid = req ? json_str(req, "sessionId", "") : "",
               *f_cwd = req ? json_str(req, "remoteCwd", "") : "", *f_proj = req ? json_str(req, "remoteProj", "") : "";
    sessions_root(root, sizeof(root));
    InvCand *cands = NULL; size_t nc = 0, cap = 0; Buf pb; buf_init(&pb);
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
                    cands[nc++] = (InvCand){ stat_mtime_ms(&st), (uint64_t)st.st_size, bs_strdup(proj), bs_strdup(sid), bfn, bs_strdup(pb.data) }; bfn = NULL;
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
        if (kept < limit && cached_hdr(cands[i].full, cands[i].mtime_ms, cands[i].size, id, cwd, sizeof(cwd), &is_sub) &&
            !is_sub && (!*f_cwd || !strcmp(cwd, f_cwd))) {
            if (kept++ > 0) buf_push_c(out, ',');
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", cands[i].proj, cands[i].sid, cands[i].fname);
            bool c1 = false; buf_push_c(out, '{');
            buf_jkv(out, &c1, "id", id); buf_jkv(out, &c1, "proj", cands[i].proj);
            buf_jkv(out, &c1, "fileName", cands[i].fname); buf_jkv(out, &c1, "fileRel", pb.data); buf_jkv(out, &c1, "cwd", cwd);
            buf_printf(out, ",\"mtimeMs\":%llu,\"size\":%llu}", (unsigned long long)cands[i].mtime_ms, (unsigned long long)cands[i].size);
        }
        free(cands[i].proj); free(cands[i].sid); free(cands[i].fname); free(cands[i].full);
    }
    free(cands); buf_free(&pb);
    Json *titles = peerd_read_json_obj(&a, bp.session_titles, 4 * 1024 * 1024);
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
        unsigned char h[20] = { (unsigned char)rl, (unsigned char)(rl >> 8), (unsigned char)(rl >> 16), (unsigned char)(rl >> 24) };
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
        BsPaths bp; bs_paths_get(&bp); Json *ex = peerd_read_json_obj(&a, bp.session_titles, 4 * 1024 * 1024);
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
    peerd_refresh_live_servers(false); BsConfig cfg; config_init_defaults(&cfg); (void)config_load(&cfg, NULL, false);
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
        BsPaths bp; bs_paths_get(&bp); Json *ko = peerd_read_json_obj(&a, bp.keys_file, 1024 * 1024); bool ck = false;
        if (ko) for (size_t i = 0; i < ko->u.obj.len; i++) if (ko->u.obj.items[i].val && ko->u.obj.items[i].val->kind == J_STR) buf_jkv(out, &ck, ko->u.obj.items[i].key, ko->u.obj.items[i].val->u.str.s);
        for (size_t i = 0; i <= cfg.n_providers; i++) {
            const char *pn = (i == cfg.n_providers) ? "openrouter" : cfg.providers[i].name; if (ko && json_get(ko, pn)) continue;
            char *pk = get_api_key(&cfg, pn); if (pk) { buf_jkv(out, &ck, pn, pk); free(pk); }
        }
    }
    buf_puts(out, "},\"servers\":"); append_servers_json(out); buf_push_c(out, '}'); config_free(&cfg); arena_free(&a);
}

void peerd_dispatch_route(PeerdConn *c, const char *method, const char *target,
                          const char *body, uint64_t cl, bool want_close,
                          const char *fp, uint64_t start_ms) {
    char path[1024] = {0}; const char *q = strchr(target, '?');
    size_t plen = q ? (size_t)(q - target) : strlen(target); if (plen >= sizeof(path)) plen = sizeof(path) - 1;
    memcpy(path, target, plen);
    Buf resp; buf_init(&resp);
    if (!strcmp(path, "/v1/status") && !strcmp(method, "GET")) {
        peerd_refresh_live_servers(false); struct utsname un = {0}; (void)uname(&un); BsPaths bp; bs_paths_get(&bp); bool c1 = true;
#if defined(__APPLE__)
        const char *os_name = "macos";
#else
        const char *os_name = "linux";
#endif
        buf_puts(&resp, "{\"ok\":true"); buf_jkv(&resp, &c1, "os", os_name);
        buf_jkv(&resp, &c1, "arch", un.machine[0] ? un.machine : "unknown");
        buf_jkv(&resp, &c1, "version", BS_VERSION); buf_jkv(&resp, &c1, "home", bp.home); buf_jkv(&resp, &c1, "fingerprint", fp);
        buf_printf(&resp, ",\"uptimeSec\":%llu,\"servers\":", (unsigned long long)((now_ms() - start_ms) / 1000ULL));
        append_servers_json(&resp); buf_push_c(&resp, '}'); peerd_queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close);
    } else if (!strcmp(path, "/v1/sessions/inventory") && !strcmp(method, "POST")) { handle_inventory(body, (size_t)cl, &resp); peerd_queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); }
    else if (!strcmp(path, "/v1/sessions/pull") && !strcmp(method, "POST")) { if (!handle_pull(body, (size_t)cl, &resp)) peerd_queue_resp(c, 200, "OK", "application/octet-stream", resp.data, resp.len, want_close); else peerd_queue_err(c, 400, "Bad Request", "missing files array", want_close); }
    else if (!strcmp(path, "/v1/sessions/push") && !strcmp(method, "POST")) { if (!handle_push(body, (size_t)cl, &resp)) peerd_queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); else peerd_queue_err(c, 400, "Bad Request", "missing entries array", want_close); }
    else if (!strcmp(path, "/v1/import") && !strcmp(method, "POST")) { handle_import(body, (size_t)cl, &resp); peerd_queue_resp(c, 200, "OK", "application/json", resp.data, resp.len, want_close); }
    else peerd_queue_err(c, 404, "Not Found", "not found", want_close);
    buf_free(&resp);
}
