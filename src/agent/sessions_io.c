#include "bs_agent.h"

/* ---------- Path, Lock & Stream Helpers ---------- */

void bs_sess_norm_path(const char *in, char *out, size_t cap) {
    if (!in || !*in) { snprintf(out, cap, "."); return; }
    char res[PATH_MAX], cwd[PATH_MAX], comb[PATH_MAX * 2];
    if (realpath(in, res)) { snprintf(out, cap, "%s", res); return; }
    if (in[0] == '/') { normalize_lexical_path(in, out, cap); return; }
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
    snprintf(comb, sizeof(comb), "%s/%s", cwd, in);
    normalize_lexical_path(comb, out, cap);
}

bool bs_sess_valid_id(const char *id) {
    if (!id || !*id) return false;
    for (size_t n = 0; id[n]; n++) {
        unsigned char c = (unsigned char)id[n];
        if (n >= 79 || (!isalnum(c) && c != '_' && c != '-')) return false;
    }
    return true;
}

uint64_t bs_sess_stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000ULL + (uint64_t)(st->st_mtimespec.tv_nsec / 1000000ULL);
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000ULL + (uint64_t)(st->st_mtim.tv_nsec / 1000000ULL);
#endif
}

static int lock_session_dir(const char *dir) {
    if (ensure_dir_p(dir, 0700) < 0) return -1;
    (void)chmod(dir, 0700);
    char lp[PATH_MAX + 32];
    int wn = snprintf(lp, sizeof(lp), "%s/session.lock", dir);
    int fd = (wn > 0 && (size_t)wn < sizeof(lp)) ? open(lp, O_CREAT | O_RDWR, 0600) : -1;
    if (fd < 0) return -1;
    while (flock(fd, LOCK_EX) != 0) { if (errno != EINTR) { close(fd); return -1; } }
    return fd;
}

static int lock_session_file_dir(const char *session_file) {
    const char *slash = strrchr(session_file, '/'); char dir[PATH_MAX];
    if (slash && slash > session_file) {
        size_t dl = (size_t)(slash - session_file);
        if (dl >= sizeof(dir)) return -1;
        memcpy(dir, session_file, dl); dir[dl] = '\0';
    } else {
        snprintf(dir, sizeof(dir), "%s", slash == session_file ? "/" : ".");
    }
    return lock_session_dir(dir);
}

static void unlock_session_dir(int fd) { if (fd >= 0) { flock(fd, LOCK_UN); close(fd); } }

static int write_all_fd(int fd, const void *data, size_t len) {
    const char *p = (const char *)data;
    for (size_t off = 0; off < len; ) {
        ssize_t w = write(fd, p + off, len - off);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        off += (size_t)w;
    }
    return 0;
}

/* ---------- Root, Project Key & Log File Discovery ---------- */

void bs_sess_resolve_harness_dir(const BsPaths *p, bool allow_env, char *out, size_t cap) {
    const char *hh = allow_env ? getenv("BS_HARNESS_HOME") : NULL;
    if (hh && *hh) { snprintf(out, cap, "%s", hh); return; }
    const char *bh = getenv("BS_HOME"); char *t = bh ? bs_strdup(bh) : NULL;
    if (t) {
        trim_ascii(t); bool set = (*t != '\0'); free(t);
        if (set) {
            char def_bs[PATH_MAX + 16], nc[PATH_MAX], nd[PATH_MAX];
            snprintf(def_bs, sizeof(def_bs), "%s/.bs", p->home);
            bs_sess_norm_path(p->bs_home, nc, sizeof(nc));
            bs_sess_norm_path(def_bs, nd, sizeof(nd));
            if (strcmp(nc, nd) != 0) { snprintf(out, cap, "%s", p->harness_home); return; }
        }
    }
    snprintf(out, cap, "%s/.dsh", p->home[0] ? p->home : ".");
}

void sessions_root(char *out, size_t cap) {
    if (!out || cap == 0) return;
    const char *es = getenv("BS_SESSION_STORE"); char *t = es ? bs_strdup(es) : NULL;
    if (t) { trim_ascii(t); if (*t) { snprintf(out, cap, "%s", t); free(t); return; } free(t); }
    BsPaths p; bs_paths_get(&p); char hdir[PATH_MAX + 16];
    bs_sess_resolve_harness_dir(&p, false, hdir, sizeof(hdir));
    snprintf(out, cap, "%s/sessions", hdir);
}

static uint32_t next_utf8_cp(const unsigned char **sp) {
    const unsigned char *s = *sp; unsigned char b = s[0];
    if (b < 0x80) { *sp = s + 1; return b; }
    if ((b & 0xE0) == 0xC0 && (s[1] & 0xC0) == 0x80) {
        *sp = s + 2; return ((uint32_t)(b & 0x1F) << 6) | (s[1] & 0x3F);
    }
    if ((b & 0xF0) == 0xE0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80) {
        *sp = s + 3; return ((uint32_t)(b & 0x0F) << 12) | ((uint32_t)(s[1] & 0x3F) << 6) | (s[2] & 0x3F);
    }
    if ((b & 0xF8) == 0xF0 && (s[1] & 0xC0) == 0x80 && (s[2] & 0xC0) == 0x80 && (s[3] & 0xC0) == 0x80) {
        *sp = s + 4; return ((uint32_t)(b & 0x07) << 18) | ((uint32_t)(s[1] & 0x3F) << 12) |
                            ((uint32_t)(s[2] & 0x3F) << 6) | (s[3] & 0x3F);
    }
    *sp = s + 1; return 0xFFFD;
}

void session_project_key(const char *cwd, char *out, size_t cap) {
    if (!out || cap == 0) return;
    Buf readable; buf_init(&readable); bool sep_run = false;
    for (const unsigned char *p = (const unsigned char *)(cwd ? cwd : ""); *p; ) {
        uint32_t cp = next_utf8_cp(&p);
        uint16_t u[2] = { (uint16_t)cp, 0 }; size_t nu = (cp > 0xFFFF) ? 2 : 1;
        if (nu == 2) {
            uint32_t v = cp - 0x10000;
            u[0] = (uint16_t)(0xD800 + (v >> 10)); u[1] = (uint16_t)(0xDC00 + (v & 0x3FF));
        }
        for (size_t i = 0; i < nu; i++) {
            if (u[i] == '/' || u[i] == '\\' || u[i] == ':') {
                if (!sep_run) { buf_push_c(&readable, '-'); sep_run = true; }
            } else if (u[i] <= 0x7F && (isalnum((unsigned char)u[i]) || u[i] == '.' || u[i] == '_' || u[i] == '-')) {
                buf_push_c(&readable, (char)u[i]); sep_run = false;
            } else { buf_printf(&readable, "~%04X", (unsigned)u[i]); sep_run = false; }
        }
    }
    const char *body = readable.data ? readable.data : "";
    while (*body == '-') body++;
    if (!*body) body = "root";
    size_t blen = strlen(body);
    snprintf(out, cap, "--%.*s--", (int)(blen > MAX_PROJ_BODY ? MAX_PROJ_BODY : blen), body);
    buf_free(&readable);
}

static size_t cwd_project_keys(const char *cwd, char keys[2][260]) {
    char ncwd[PATH_MAX]; session_project_key(cwd, keys[0], 260);
    bs_sess_norm_path(cwd, ncwd, sizeof(ncwd)); session_project_key(ncwd, keys[1], 260);
    return strcmp(keys[0], keys[1]) == 0 ? 1 : 2;
}

void bs_sess_each_project_dir(const char *root, const char *cwd, bs_sess_proj_dir_cb cb, void *ctx) {
    Buf pdir; buf_init(&pdir);
    if (cwd && *cwd) {
        char keys[2][260]; size_t nk = cwd_project_keys(cwd, keys);
        for (size_t i = 0; i < nk; i++) {
            buf_clear(&pdir); buf_printf(&pdir, "%s/%s", root, keys[i]);
            if (!cb(pdir.data, ctx)) break;
        }
    } else {
        DIR *rp = opendir(root);
        for (struct dirent *pe; rp && (pe = readdir(rp)) != NULL; ) {
            if (pe->d_name[0] == '.') continue;
            buf_clear(&pdir); buf_printf(&pdir, "%s/%s", root, pe->d_name);
            if (!cb(pdir.data, ctx)) break;
        }
        if (rp) closedir(rp);
    }
    buf_free(&pdir);
}

bool is_temp_project_key(const char *key) {
    return key && (strcasecmp(key, "_no-cwd") == 0 || strncasecmp(key, "--var-folders-", 14) == 0 ||
                   strncasecmp(key, "--private-var-folders-", 22) == 0 || strncasecmp(key, "--tmp-", 6) == 0);
}

static bool log_version_key(const char *name, uint64_t *ver_out, uint8_t *zstd_out) {
    if (strncmp(name, "session", 7) != 0) return false;
    const char *rest = name + 7; uint64_t ver = 0;
    if (strncmp(rest, ".v", 2) == 0) {
        const char *d = rest + 2;
        if (!isdigit((unsigned char)*d)) return false;
        while (isdigit((unsigned char)*d)) ver = ver * 10 + (uint64_t)(*d++ - '0');
        rest = d;
    }
    if (strcmp(rest, ".jsonl.zstd") == 0) { *ver_out = ver; *zstd_out = 1; return true; }
    if (strcmp(rest, ".jsonl") == 0) { *ver_out = ver; *zstd_out = 0; return true; }
    return false;
}

bool bs_sess_find_best_log(const char *dir, Buf *out_path, char *out_name, size_t name_cap) {
    DIR *dp = opendir(dir);
    if (!dp) return false;
    bool found = false; uint64_t best_v = 0; uint8_t best_z = 0; char best[256] = {0};
    for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
        uint64_t v = 0; uint8_t z = 0;
        if (!log_version_key(de->d_name, &v, &z) || strlen(de->d_name) >= sizeof(best)) continue;
        if (!found || v > best_v || (v == best_v && z > best_z)) {
            found = true; best_v = v; best_z = z; memcpy(best, de->d_name, strlen(de->d_name) + 1);
        }
    }
    closedir(dp);
    if (!found) return false;
    if (out_path) { buf_clear(out_path); buf_printf(out_path, "%s/%s", dir, best); }
    if (out_name && name_cap > 0) snprintf(out_name, name_cap, "%.*s", (int)(name_cap - 1), best);
    return true;
}

/* ---------- Create & Append ---------- */

static void resolve_mode_preset_policy(const char *mode_str, const char **preset, const char **policy) {
    static const struct { const char *m, *p, *a; } map[] = {
        {"plan", "read-only", "reject"}, {"read-only", "read-only", "reject"}, {"readonly", "read-only", "reject"},
        {"auto", "workspace-write", "never"}, {"agent", "workspace-write", "never"},
        {"dont-ask", "workspace-write", "reject"}, {"dontask", "workspace-write", "reject"},
        {"always-approve", "danger-full-access", "never"},
        {"danger-full-access", "danger-full-access", "never"}, {"full-access", "danger-full-access", "never"},
    };
    *preset = "workspace-write"; *policy = "on-request";
    for (size_t i = 0; mode_str && *mode_str && i < sizeof(map) / sizeof(map[0]); i++) {
        if (strcasecmp(mode_str, map[i].m) == 0) { *preset = map[i].p; *policy = map[i].a; return; }
    }
}

void bs_sess_json_str_kv(Buf *b, const char *k, const char *v, bool comma) {
    if (comma) buf_push_c(b, ',');
    buf_printf(b, "\"%s\":\"", k);
    const char *s = v ? v : ""; json_escape_append(b, s, strlen(s)); buf_push_c(b, '"');
}

static void f1_event(Buf *b, const char *type, int seq, uint64_t ts,
                     const char *k1, const char *v1, const char *k2, const char *v2) {
    buf_push_c(b, '{'); bs_sess_json_str_kv(b, "type", type, false);
    buf_printf(b, ",\"seq\":%d,\"time\":%llu,\"data\":{", seq, (unsigned long long)ts);
    bs_sess_json_str_kv(b, k1, v1, false);
    if (k2) bs_sess_json_str_kv(b, k2, v2, true);
    buf_puts(b, "}}\n");
}

int session_create_file(const char *id, const char *cwd, const char *provider,
                        const char *model, const char *mode_str,
                        const char *origin, const char *parent_id, size_t depth,
                        char *out_path, size_t path_cap) {
    if (!bs_sess_valid_id(id)) return -1;
    const char *cwd_s = cwd ? cwd : ""; char root[PATH_MAX], pkey[260];
    sessions_root(root, sizeof(root)); session_project_key(cwd_s, pkey, sizeof(pkey));

    Buf path, f0, f1, content;
    buf_init(&path); buf_init(&f0); buf_init(&f1); buf_init(&content);
    buf_printf(&path, "%s/%s", root, pkey);
    if (ensure_dir_p(path.data, 0700) == 0) (void)chmod(path.data, 0700);
    buf_printf(&path, "/%s", id);
    if (ensure_dir_p(path.data, 0700) < 0) { buf_free(&path); return -1; }
    (void)chmod(path.data, 0700);

    uint64_t ts = now_ms();
    bool is_sub = (origin && strcmp(origin, "subagent") == 0) || (parent_id && *parent_id);
    buf_puts(&f0, "{\"type\":\"session\",\"version\":4");
    bs_sess_json_str_kv(&f0, "id", id, true); buf_printf(&f0, ",\"createdAt\":%llu", (unsigned long long)ts);
    bs_sess_json_str_kv(&f0, "cwd", cwd_s, true);
    if (is_sub) {
        buf_puts(&f0, ",\"origin\":\"subagent\"");
        bs_sess_json_str_kv(&f0, "parentSession", parent_id ? parent_id : "", true);
    } else {
        buf_puts(&f0, ",\"isSeeded\":false");
    }
    buf_printf(&f0, ",\"delegationDepth\":%zu}\n", depth);

    const char *preset = NULL, *policy = NULL; int seq = 0;
    resolve_mode_preset_policy(mode_str, &preset, &policy);
    f1_event(&f1, "permission/preset", seq++, ts, "preset", preset, NULL, NULL);
    if (!is_sub) {
        f1_event(&f1, "sandbox/mode", seq++, ts, "mode", preset, NULL, NULL);
        f1_event(&f1, "approval/policy", seq++, ts, "policy", policy, NULL, NULL);
    }
    f1_event(&f1, "model/selection", seq++, ts, "provider", provider, "model", model);
    if (is_sub) f1_event(&f1, "approval/policy", seq++, ts, "policy", policy, NULL, NULL);

    int rc = zstd_compress_frame(f0.data, f0.len, 3, &content);
    if (rc == 0) rc = zstd_compress_frame(f1.data, f1.len, 3, &content);
    if (rc == 0) {
        int lfd = lock_session_dir(path.data);
        buf_puts(&path, "/session.v4.jsonl.zstd");
        rc = (lfd < 0) ? -1 : write_atomic(path.data, content.data, content.len, 0600);
        unlock_session_dir(lfd);
    }
    if (rc == 0 && out_path && path_cap > 0) snprintf(out_path, path_cap, "%s", path.data);
    buf_free(&f0); buf_free(&f1); buf_free(&content); buf_free(&path);
    return rc;
}

static bool file_is_zstd(const char *path) {
    size_t n = strlen(path);
    if (n >= 5 && strcmp(path + n - 5, ".zstd") == 0) return true;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return false;
    unsigned char m[4]; ssize_t r = read(fd, m, 4); close(fd);
    return r == 4 && m[0] == 0x28 && m[1] == 0xb5 && m[2] == 0x2f && m[3] == 0xfd;
}

static void repair_torn_plaintext(const char *path) {
    Buf cur; buf_init(&cur);
    if (read_file_buf(path, 64 * 1024 * 1024, &cur) == 0 && cur.len > 0) {
        const unsigned char *u = (const unsigned char *)cur.data;
        bool z = cur.len >= 4 && u[0] == 0x28 && u[1] == 0xb5 && u[2] == 0x2f && u[3] == 0xfd;
        if (!z && cur.data[cur.len - 1] != '\n') {
            size_t cut = cur.len; while (cut > 0 && cur.data[cut - 1] != '\n') cut--;
            int fd = open(path, O_WRONLY);
            if (fd >= 0) { (void)ftruncate(fd, (off_t)cut); close(fd); }
        }
    }
    buf_free(&cur);
}

static void put_le(unsigned char *p, uint64_t v, int nbytes) {
    for (int i = 0; i < nbytes; i++) p[i] = (unsigned char)((v >> (8 * i)) & 0xFF);
}

int session_append_event(const char *session_file, uint64_t seq, const char *type, const char *data_json) {
    if (!session_file || !*session_file || !type) return -1;
    int lfd = lock_session_file_dir(session_file);
    if (lfd < 0) return -1;

    Buf line, payload; buf_init(&line); buf_init(&payload);
    buf_push_c(&line, '{'); bs_sess_json_str_kv(&line, "type", type, false);
    buf_printf(&line, ",\"seq\":%llu,\"time\":%llu,\"data\":%s}\n", (unsigned long long)seq,
               (unsigned long long)now_ms(), (data_json && *data_json) ? data_json : "{}");

    bool use_zstd = file_is_zstd(session_file);
    int rc = use_zstd ? zstd_compress_frame(line.data, line.len, 3, &payload) : 0;
    if (!use_zstd) { repair_torn_plaintext(session_file); buf_push(&payload, line.data, line.len); }

    if (rc == 0) {
        struct stat st; uint64_t prev_size = (stat(session_file, &st) == 0) ? (uint64_t)st.st_size : 0;
        int fd = open(session_file, O_WRONLY | O_CREAT | O_APPEND, 0600);
        if (fd < 0 || write_all_fd(fd, payload.data, payload.len) < 0 || fsync(fd) < 0) rc = -1;
        if (fd >= 0) close(fd);
        char idx[PATH_MAX + 8];
        if (rc == 0 && use_zstd && snprintf(idx, sizeof(idx), "%s.idx", session_file) < (int)sizeof(idx) &&
            stat(idx, &st) == 0) {
            unsigned char rec[TRACE_IDX_BYTES];
            put_le(rec, prev_size, 8); put_le(rec + 8, (uint32_t)payload.len, 4); put_le(rec + 12, (uint32_t)seq, 4);
            int ifd = open(idx, O_WRONLY | O_APPEND, 0600);
            if (ifd >= 0) { (void)write_all_fd(ifd, rec, sizeof(rec)); (void)fsync(ifd); close(ifd); }
        }
    }
    unlock_session_dir(lfd); buf_free(&line); buf_free(&payload);
    return rc;
}

/* ---------- Header, Streaming & Re-anchor ---------- */

int session_read_header(const char *session_file, Arena *a, Json **out_header) {
    if (!session_file || !a || !out_header) return -1;
    *out_header = NULL; Buf line; buf_init(&line);
    if (zstd_read_frame0(session_file, &line) < 0 || line.len == 0) { buf_free(&line); return -1; }
    Json *hdr = json_parse(a, line.data, line.len, NULL, 0); buf_free(&line);
    if (!hdr || hdr->kind != J_OBJ) return -1;
    *out_header = hdr; return 0;
}

typedef struct { zstd_line_cb cb; void *ctx; } StreamWrap;

static int stream_skip_empty_cb(const char *line, size_t len, void *ctx) {
    StreamWrap *w = (StreamWrap *)ctx; size_t s = 0;
    while (s < len && isspace((unsigned char)line[s])) s++;
    while (len > s && isspace((unsigned char)line[len - 1])) len--;
    return (len == s) ? 0 : w->cb(line + s, len - s, w->ctx);
}

int session_stream_events(const char *session_file, zstd_line_cb cb, void *ctx) {
    if (!session_file || !cb) return -1;
    StreamWrap w = { cb, ctx };
    return zstd_stream_lines(session_file, stream_skip_empty_cb, &w);
}

int session_reanchor_cwd(const char *session_file, const char *new_cwd, Buf *out_bytes) {
    if (!session_file || !new_cwd) return -1;
    int lfd = lock_session_file_dir(session_file);
    if (lfd < 0) return -1;
    struct stat st; bool has_mtime = (stat(session_file, &st) == 0);
    uint64_t orig_mtime = has_mtime ? bs_sess_stat_mtime_ms(&st) : 0;
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    int rc = session_read_header(session_file, &a, &hdr);
    if (rc == 0 && strcmp(json_str(hdr, "type", ""), "session") != 0) rc = -1;

    Buf new_line, rewritten; buf_init(&new_line); buf_init(&rewritten);
    char ncwd[PATH_MAX]; ncwd[0] = '\0';
    if (rc == 0) {
        bs_sess_norm_path(new_cwd, ncwd, sizeof(ncwd));
        json_obj_set(&a, hdr, "cwd", json_new_str(&a, ncwd)); json_write(&new_line, hdr);
        rc = zstd_rewrite_frame0(session_file, new_line.data, new_line.len, &rewritten);
    }
    if (rc == 0 && (rc = write_atomic(session_file, rewritten.data, rewritten.len, 0600)) == 0) {
        if (has_mtime) (void)set_file_mtime_ms(session_file, orig_mtime);
        char idx[PATH_MAX + 8];
        if (snprintf(idx, sizeof(idx), "%s.idx", session_file) < (int)sizeof(idx)) (void)unlink(idx);
        if (out_bytes) { buf_clear(out_bytes); buf_push(out_bytes, rewritten.data, rewritten.len); }
    }
    buf_free(&new_line); buf_free(&rewritten); arena_free(&a);
    if (rc == 0 && !out_bytes) {
        const char *fslash = strrchr(session_file, '/');
        if (fslash && fslash > session_file) {
            const char *id_slash = fslash - 1;
            while (id_slash > session_file && *id_slash != '/') id_slash--;
            const char *proj_slash = (*id_slash == '/' && id_slash > session_file) ? id_slash - 1 : NULL;
            while (proj_slash && proj_slash > session_file && *proj_slash != '/') proj_slash--;
            if (proj_slash && *proj_slash == '/') {
                size_t rlen = (size_t)(proj_slash - session_file), oplen = (size_t)(id_slash - (proj_slash + 1)), ilen = (size_t)(fslash - (id_slash + 1));
                char new_proj[260]; session_project_key(ncwd, new_proj, sizeof(new_proj));
                if (oplen > 0 && ilen > 0 && (strlen(new_proj) != oplen || memcmp(proj_slash + 1, new_proj, oplen) != 0)) {
                    Buf os, op, np, ns; buf_init(&os); buf_init(&op); buf_init(&np); buf_init(&ns);
                    buf_push(&os, session_file, (size_t)(fslash - session_file)); buf_push(&op, session_file, (size_t)(id_slash - session_file));
                    buf_printf(&np, rlen > 0 ? "%.*s/%s" : "/%s", rlen > 0 ? (int)rlen : 0, rlen > 0 ? session_file : new_proj, new_proj);
                    if (rlen == 0) { buf_clear(&np); buf_printf(&np, "/%s", new_proj); }
                    buf_printf(&ns, "%s/%.*s", np.data, (int)ilen, id_slash + 1);
                    if (ensure_dir_p(np.data, 0700) == 0) { (void)chmod(np.data, 0700); if (rename(os.data, ns.data) == 0) (void)rmdir(op.data); else rc = -1; }
                    else rc = -1;
                    buf_free(&os); buf_free(&op); buf_free(&np); buf_free(&ns);
                }
            }
        }
    }
    unlock_session_dir(lfd); return rc;
}

int session_rename(const char *id, const char *title) {
    if (!id || !*id) return -1;
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 4096);
    Json *obj = bs_sess_load_titles_obj(&a); if (!obj) obj = json_new_obj(&a);
    if (!title || !*title) { if (!json_get(obj, id)) { arena_free(&a); return 0; } json_obj_del(obj, id); }
    else json_obj_set(&a, obj, id, json_new_str(&a, title));
    Buf out; buf_init(&out); json_write(&out, obj); buf_push_c(&out, '\n');
    int rc = write_atomic(p.session_titles, out.data, out.len, 0600);
    buf_free(&out); arena_free(&a); return rc;
}

static uint64_t walk_path_tree(const char *path, bool remove_tree) {
    struct stat st;
    if (lstat(path, &st) != 0 || (!remove_tree && S_ISLNK(st.st_mode))) return 0;
    if (!S_ISDIR(st.st_mode)) { if (remove_tree) (void)unlink(path); return (uint64_t)st.st_size; }
    DIR *dp = opendir(path); uint64_t sum = 0;
    if (dp) {
        Buf sub; buf_init(&sub);
        for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            buf_clear(&sub); buf_printf(&sub, "%s/%s", path, de->d_name); sum += walk_path_tree(sub.data, remove_tree);
        }
        buf_free(&sub); closedir(dp);
    }
    if (remove_tree) (void)rmdir(path);
    return sum;
}

int session_delete(const char *id, const char *cwd) {
    if (!bs_sess_valid_id(id)) return -1;
    char dir[PATH_MAX], root[PATH_MAX], nroot[PATH_MAX], ndir[PATH_MAX];
    if (!bs_sess_find_dir_by_id(id, cwd, dir, sizeof(dir)) && !(cwd && bs_sess_find_dir_by_id(id, NULL, dir, sizeof(dir)))) return -1;
    sessions_root(root, sizeof(root)); bs_sess_norm_path(root, nroot, sizeof(nroot)); bs_sess_norm_path(dir, ndir, sizeof(ndir));
    size_t rlen = strlen(nroot); if (strncmp(ndir, nroot, rlen) != 0 || ndir[rlen] != '/') return -1;
    Buf trash; buf_init(&trash); buf_printf(&trash, "%s/.deleting-%d-%llu-%s", root, (int)getpid(), (unsigned long long)now_ms(), id);
    int rc = rename(dir, trash.data);
    if (rc != 0 && errno != ENOENT) { buf_free(&trash); return -1; }
    if (rc == 0) (void)walk_path_tree(trash.data, true);
    buf_free(&trash); char *slash = strrchr(dir, '/'); if (slash && slash > dir) { *slash = '\0'; (void)rmdir(dir); }
    (void)session_rename(id, ""); return 0;
}

void bs_disk_usage_report(bool as_json, Buf *out) {
    if (!out) return;
    BsPaths p; bs_paths_get(&p); char sroot[PATH_MAX], hdir[PATH_MAX + 16];
    sessions_root(sroot, sizeof(sroot)); bs_sess_resolve_harness_dir(&p, true, hdir, sizeof(hdir));
    const char *areas[7] = { "sessions", "session cache", "worktrees", "logs", "cache", "skills", "total" };
    const char *bases[7] = { sroot, hdir, p.bs_home, p.logs_dir, p.bs_home, p.bs_home, p.bs_home };
    const char *subs[7]  = { NULL, "/storages", "/worktrees", NULL, "/cache", "/skills", NULL };
    if (as_json) buf_push_c(out, '[');
    for (size_t i = 0; i < 7; i++) {
        char pbuf[PATH_MAX + 32];
        const char *path = subs[i] ? (snprintf(pbuf, sizeof(pbuf), "%s%s", bases[i], subs[i]), pbuf) : bases[i];
        uint64_t bytes = walk_path_tree(path, false);
        if (as_json) {
            if (i > 0) buf_push_c(out, ',');
            buf_push_c(out, '{'); bs_sess_json_str_kv(out, "area", areas[i], false); bs_sess_json_str_kv(out, "path", path, true);
            buf_printf(out, ",\"bytes\":%llu}", (unsigned long long)bytes);
        } else buf_printf(out, "%-14s %12llu  %s\n", areas[i], (unsigned long long)bytes, path);
    }
    if (as_json) buf_puts(out, "]\n");
}
