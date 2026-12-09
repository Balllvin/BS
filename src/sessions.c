#include "bs.h"

#define MAX_PROJ_BODY 251
#define TRACE_IDX_BYTES 16

/* ---------- Path, String, UTF-8/UTF-16 & Lock Helpers ---------- */

static void norm_path(const char *in, char *out, size_t cap) {
    if (!in || !*in) { snprintf(out, cap, "."); return; }
    char res[PATH_MAX], cwd[PATH_MAX], comb[PATH_MAX * 2];
    if (realpath(in, res)) { snprintf(out, cap, "%s", res); return; }
    if (in[0] == '/') { normalize_lexical_path(in, out, cap); return; }
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
    snprintf(comb, sizeof(comb), "%s/%s", cwd, in);
    normalize_lexical_path(comb, out, cap);
}

static bool valid_session_id(const char *id) {
    if (!id || !*id) return false;
    for (size_t n = 0; id[n]; n++) {
        unsigned char c = (unsigned char)id[n];
        if (n >= 79 || (!isalnum(c) && c != '_' && c != '-')) return false;
    }
    return true;
}

static uint64_t stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000ULL + (uint64_t)(st->st_mtimespec.tv_nsec / 1000000ULL);
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000ULL + (uint64_t)(st->st_mtim.tv_nsec / 1000000ULL);
#endif
}

static void utf8_copy_trunc(char *dst, size_t cap, const char *src, size_t max_chars) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    const unsigned char *s = (const unsigned char *)src;
    size_t out_i = 0;
    for (size_t chars = 0; *s && chars < max_chars; chars++) {
        size_t clen = (*s < 0x80) ? 1 : ((*s & 0xE0) == 0xC0) ? 2 : ((*s & 0xF0) == 0xE0) ? 3 :
                      ((*s & 0xF8) == 0xF0) ? 4 : 1;
        for (size_t k = 1; k < clen; k++) { if ((s[k] & 0xC0) != 0x80) { clen = k; break; } }
        if (out_i + clen >= cap) break;
        memcpy(dst + out_i, s, clen); out_i += clen; s += clen;
    }
    dst[out_i] = '\0';
}

static bool ascii_strstr_ci(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay) return false;
    size_t nlen = strlen(needle);
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nlen && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nlen) return true;
    }
    return false;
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

static void resolve_harness_dir(const BsPaths *p, bool allow_env, char *out, size_t cap) {
    const char *hh = allow_env ? getenv("BS_HARNESS_HOME") : NULL;
    if (hh && *hh) { snprintf(out, cap, "%s", hh); return; }
    const char *bh = getenv("BS_HOME"); char *t = bh ? bs_strdup(bh) : NULL;
    if (t) {
        trim_ascii(t); bool set = (*t != '\0'); free(t);
        if (set) {
            char def_bs[PATH_MAX + 16], nc[PATH_MAX], nd[PATH_MAX];
            snprintf(def_bs, sizeof(def_bs), "%s/.bs", p->home);
            norm_path(p->bs_home, nc, sizeof(nc)); norm_path(def_bs, nd, sizeof(nd));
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
    resolve_harness_dir(&p, false, hdir, sizeof(hdir));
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
    norm_path(cwd, ncwd, sizeof(ncwd)); session_project_key(ncwd, keys[1], 260);
    return strcmp(keys[0], keys[1]) == 0 ? 1 : 2;
}
typedef bool (*proj_dir_cb)(const char *proj_dir, void *ctx);
static void each_project_dir(const char *root, const char *cwd, proj_dir_cb cb, void *ctx) {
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

static bool find_best_log(const char *dir, Buf *out_path, char *out_name, size_t name_cap) {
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

static void json_str_kv(Buf *b, const char *k, const char *v, bool comma) {
    if (comma) buf_push_c(b, ',');
    buf_printf(b, "\"%s\":\"", k);
    const char *s = v ? v : ""; json_escape_append(b, s, strlen(s)); buf_push_c(b, '"');
}
static void f1_event(Buf *b, const char *type, int seq, uint64_t ts,
                     const char *k1, const char *v1, const char *k2, const char *v2) {
    buf_push_c(b, '{'); json_str_kv(b, "type", type, false);
    buf_printf(b, ",\"seq\":%d,\"time\":%llu,\"data\":{", seq, (unsigned long long)ts);
    json_str_kv(b, k1, v1, false);
    if (k2) json_str_kv(b, k2, v2, true);
    buf_puts(b, "}}\n");
}

int session_create_file(const char *id, const char *cwd, const char *provider,
                        const char *model, const char *mode_str,
                        const char *origin, const char *parent_id, size_t depth,
                        char *out_path, size_t path_cap) {
    if (!valid_session_id(id)) return -1;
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
    json_str_kv(&f0, "id", id, true); buf_printf(&f0, ",\"createdAt\":%llu", (unsigned long long)ts);
    json_str_kv(&f0, "cwd", cwd_s, true);
    if (is_sub) {
        buf_puts(&f0, ",\"origin\":\"subagent\"");
        json_str_kv(&f0, "parentSession", parent_id ? parent_id : "", true);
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
    buf_push_c(&line, '{'); json_str_kv(&line, "type", type, false);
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
    uint64_t orig_mtime = has_mtime ? stat_mtime_ms(&st) : 0;
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    int rc = session_read_header(session_file, &a, &hdr);
    if (rc == 0 && strcmp(json_str(hdr, "type", ""), "session") != 0) rc = -1;

    Buf new_line, rewritten; buf_init(&new_line); buf_init(&rewritten);
    char ncwd[PATH_MAX]; ncwd[0] = '\0';
    if (rc == 0) {
        norm_path(new_cwd, ncwd, sizeof(ncwd));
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
            if (*id_slash == '/' && id_slash > session_file) {
                const char *proj_slash = id_slash - 1;
                while (proj_slash > session_file && *proj_slash != '/') proj_slash--;
                if (*proj_slash == '/' && proj_slash >= session_file) {
                    size_t rlen = (size_t)(proj_slash - session_file);
                    size_t oplen = (size_t)(id_slash - (proj_slash + 1));
                    size_t ilen = (size_t)(fslash - (id_slash + 1));
                    char new_proj[260];
                    session_project_key(ncwd, new_proj, sizeof(new_proj));
                    if (oplen > 0 && ilen > 0 &&
                        (strlen(new_proj) != oplen || memcmp(proj_slash + 1, new_proj, oplen) != 0)) {
                        Buf old_sdir, old_pdir, new_pdir, new_sdir;
                        buf_init(&old_sdir); buf_init(&old_pdir); buf_init(&new_pdir); buf_init(&new_sdir);
                        buf_push(&old_sdir, session_file, (size_t)(fslash - session_file));
                        buf_push(&old_pdir, session_file, (size_t)(id_slash - session_file));
                        if (rlen > 0) buf_printf(&new_pdir, "%.*s/%s", (int)rlen, session_file, new_proj);
                        else buf_printf(&new_pdir, "/%s", new_proj);
                        buf_printf(&new_sdir, "%s/%.*s", new_pdir.data, (int)ilen, id_slash + 1);
                        if (ensure_dir_p(new_pdir.data, 0700) == 0) {
                            (void)chmod(new_pdir.data, 0700);
                            if (rename(old_sdir.data, new_sdir.data) == 0) (void)rmdir(old_pdir.data);
                            else rc = -1;
                        } else {
                            rc = -1;
                        }
                        buf_free(&old_sdir); buf_free(&old_pdir); buf_free(&new_pdir); buf_free(&new_sdir);
                    }
                }
            }
        }
    }
    unlock_session_dir(lfd);
    return rc;
}

/* ---------- Bounded Min-Heap & Session Listing ---------- */

typedef struct { char *file_path; char file_name[64]; uint64_t mtime_ms; uint64_t size; } SessionCand;
typedef struct { SessionCand *items; size_t len, cap; bool bounded; } CandHeap;

static void heap_sift(SessionCand *a, size_t n, size_t i, bool up) {
    while (!up || i > 0) {
        size_t t = i;
        if (up) { size_t p = (i - 1) / 2; if (a[p].mtime_ms <= a[i].mtime_ms) break; t = p; }
        else {
            size_t l = 2 * i + 1, r = 2 * i + 2;
            if (l < n && a[l].mtime_ms < a[t].mtime_ms) t = l;
            if (r < n && a[r].mtime_ms < a[t].mtime_ms) t = r;
            if (t == i) break;
        }
        SessionCand tmp = a[i]; a[i] = a[t]; a[t] = tmp; i = t;
    }
}
static void heap_push(CandHeap *h, const char *path, const char *fname, uint64_t mtime, uint64_t sz) {
    SessionCand *c = NULL;
    if (h->bounded && h->len == h->cap) {
        if (mtime <= h->items[0].mtime_ms) return;
        free(h->items[0].file_path); c = &h->items[0];
    } else {
        if (h->len == h->cap) {
            size_t nc = h->cap ? h->cap * 2 : 64; SessionCand *ni = realloc(h->items, nc * sizeof(*ni));
            if (!ni) return;
            h->items = ni; h->cap = nc;
        }
        c = &h->items[h->len++];
    }
    c->file_path = bs_strdup(path); snprintf(c->file_name, sizeof(c->file_name), "%s", fname);
    c->mtime_ms = mtime; c->size = sz;
    if (h->bounded) heap_sift(h->items, h->len, (size_t)(c - h->items), c != &h->items[0]);
}
static int cmp_cand_desc(const void *pa, const void *pb) {
    const SessionCand *a = (const SessionCand *)pa, *b = (const SessionCand *)pb;
    return (a->mtime_ms < b->mtime_ms) - (a->mtime_ms > b->mtime_ms);
}

static bool scan_project_cb(const char *proj_dir, void *ctx) {
    struct stat pst;
    if (stat(proj_dir, &pst) != 0 || !S_ISDIR(pst.st_mode)) return true;
    DIR *dp = opendir(proj_dir);
    if (!dp) return true;
    Buf sdir, lpath; buf_init(&sdir); buf_init(&lpath);
    for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
        if (de->d_name[0] == '.') continue;
        buf_clear(&sdir); buf_printf(&sdir, "%s/%s", proj_dir, de->d_name);
        struct stat dst, fst; char fname[64];
        if (stat(sdir.data, &dst) == 0 && S_ISDIR(dst.st_mode) &&
            find_best_log(sdir.data, &lpath, fname, sizeof(fname)) &&
            stat(lpath.data, &fst) == 0 && S_ISREG(fst.st_mode)) {
            heap_push((CandHeap *)ctx, lpath.data, fname, stat_mtime_ms(&fst), (uint64_t)fst.st_size);
        }
    }
    buf_free(&sdir); buf_free(&lpath); closedir(dp);
    return true;
}

static void text_of_json(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    for (size_t i = 0; c->kind == J_ARR && i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i];
        if (strcmp(json_str(it, "type", ""), "text") == 0) {
            const Json *t = json_get(it, "text");
            if (t && t->kind == J_STR && t->u.str.s) buf_push(out, t->u.str.s, t->u.str.len);
        }
    }
}

typedef struct { SessionMeta *m; char event_title[256]; } MetaStreamCtx;

static int summarize_event_cb(const char *line, size_t len, void *vctx) {
    MetaStreamCtx *sc = (MetaStreamCtx *)vctx;
    bool maybe_turn = len < 2048 && memmem(line, len, "\"turn/end\"", 10) != NULL;
    bool maybe_title = len < 4096 && memmem(line, len, "\"session/title\"", 15) != NULL;
    bool maybe_user = !sc->m->first_prompt[0] &&
        (memmem(line, len, "\"user/message\"", 14) != NULL ||
         memmem(line, len, "\"message/add\"", 13) != NULL);
    if (!maybe_turn && !maybe_title && !maybe_user) return 0;

    Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL;
    if (data && strcmp(tp, "session/title") == 0) {
        const char *t = json_str(data, "title", "");
        if (*t) utf8_copy_trunc(sc->event_title, sizeof(sc->event_title), t, 200);
    } else if (data && strcmp(tp, "turn/end") == 0) {
        if (strcmp(json_str(json_get(data, "reason"), "kind", ""), "completed") == 0) sc->m->turns++;
    } else if (data && strcmp(tp, "user/message") == 0 && !sc->m->first_prompt[0] &&
               strcmp(json_str(json_get(data, "source"), "kind", ""), "user") == 0) {
        Buf txt; buf_init(&txt); text_of_json(json_get(data, "content"), &txt);
        if (txt.data && txt.len > 0) utf8_copy_trunc(sc->m->first_prompt, sizeof(sc->m->first_prompt), txt.data, 200);
        buf_free(&txt);
    }
    arena_free(&a); return 0;
}

static Json *load_titles_obj(Arena *a) {
    BsPaths p; bs_paths_get(&p); Buf raw; buf_init(&raw); Json *obj = NULL;
    if (read_file_buf(p.session_titles, 4 * 1024 * 1024, &raw) == 0 && raw.len > 0) {
        Json *parsed = json_parse(a, raw.data, raw.len, NULL, 0);
        if (parsed && parsed->kind == J_OBJ) obj = parsed;
    }
    buf_free(&raw); return obj;
}

static bool build_meta_from_cand(const char *file_path, const char *file_name,
                                 uint64_t mtime_ms, uint64_t size,
                                 const Json *titles_obj, SessionMeta *out) {
    memset(out, 0, sizeof(*out));
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    if (session_read_header(file_path, &a, &hdr) < 0) { arena_free(&a); return false; }
    const char *id = json_str(hdr, "id", ""); const Json *ps = json_get(hdr, "parentSession");
    if (!*id || strcmp(json_str(hdr, "origin", ""), "subagent") == 0 || (ps && ps->kind != J_NULL)) {
        arena_free(&a); return false;
    }
    snprintf(out->id, sizeof(out->id), "%s", id); snprintf(out->cwd, sizeof(out->cwd), "%s", json_str(hdr, "cwd", ""));
    snprintf(out->file, sizeof(out->file), "%s", file_path);
    snprintf(out->file_name, sizeof(out->file_name), "%s", file_name);
    out->mtime_ms = mtime_ms; out->size = size; arena_free(&a);

    MetaStreamCtx sc = { .m = out }; (void)session_stream_events(file_path, summarize_event_cb, &sc);
    const char *ct = titles_obj ? json_str(titles_obj, out->id, "") : "";
    if (*ct) utf8_copy_trunc(out->title, sizeof(out->title), ct, 200);
    else if (sc.event_title[0]) snprintf(out->title, sizeof(out->title), "%s", sc.event_title);
    else if (out->first_prompt[0]) utf8_copy_trunc(out->title, sizeof(out->title), out->first_prompt, 40);
    else snprintf(out->title, sizeof(out->title), "(untitled)");
    return true;
}

int session_list(const char *filter_cwd, bool all_projects, size_t limit,
                 SessionMeta **out_items, size_t *out_n) {
    if (!out_items || !out_n) return -1;
    *out_items = NULL; *out_n = 0;

    char root[PATH_MAX], cwdbuf[PATH_MAX]; sessions_root(root, sizeof(root));
    const char *cwd = all_projects ? NULL :
        ((filter_cwd && *filter_cwd) ? filter_cwd : (getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : "."));

    Arena ta; arena_init(&ta, 4096); Json *titles_obj = load_titles_obj(&ta);
    SessionMeta *res = NULL; size_t count = 0;

    for (int pass = 0; pass < 2; pass++) {
        CandHeap heap = {0};
        if (limit > 0 && pass == 0) {
            heap.bounded = true; heap.cap = limit * 2 + 16;
            if (!(heap.items = calloc(heap.cap, sizeof(*heap.items)))) { arena_free(&ta); return -1; }
        }
        each_project_dir(root, cwd, scan_project_cb, &heap);
        if (heap.len == 0) { free(heap.items); arena_free(&ta); return 0; }
        qsort(heap.items, heap.len, sizeof(*heap.items), cmp_cand_desc);

        size_t out_cap = (limit > 0 && limit < heap.len) ? limit : heap.len;
        count = 0;
        res = calloc(out_cap, sizeof(*res));
        for (size_t i = 0; res && i < heap.len && (limit == 0 || count < limit); i++) {
            SessionMeta meta;
            if (build_meta_from_cand(heap.items[i].file_path, heap.items[i].file_name,
                                     heap.items[i].mtime_ms, heap.items[i].size, titles_obj, &meta)) res[count++] = meta;
        }
        bool capped = (pass == 0 && limit > 0 && count < limit && heap.bounded && heap.len == heap.cap);
        for (size_t i = 0; i < heap.len; i++) free(heap.items[i].file_path);
        free(heap.items);
        if (!res) { arena_free(&ta); return -1; }
        if (!capped) break;
        free(res); res = NULL;
    }
    arena_free(&ta);
    *out_items = count ? res : (free(res), NULL); *out_n = count;
    return 0;
}

/* ---------- Find, Rename, Delete ---------- */

typedef struct { const char *id; char *out_dir; size_t cap; bool hit; } FindIdCtx;
static bool find_id_cb(const char *proj_dir, void *vctx) {
    FindIdCtx *fc = (FindIdCtx *)vctx; struct stat st;
    int wn = snprintf(fc->out_dir, fc->cap, "%s/%s", proj_dir, fc->id);
    if (wn > 0 && (size_t)wn < fc->cap && stat(fc->out_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        fc->hit = true; return false;
    }
    return true;
}
static bool find_session_dir_by_id(const char *id, const char *cwd, char *out_dir, size_t cap) {
    if (!valid_session_id(id)) return false;
    char root[PATH_MAX]; sessions_root(root, sizeof(root));
    FindIdCtx fc = { id, out_dir, cap, false };
    each_project_dir(root, (cwd && *cwd) ? cwd : NULL, find_id_cb, &fc);
    return fc.hit;
}
typedef struct { const char *needle; bool hit; } SearchCtx;
static int event_search_cb(const char *line, size_t len, void *vctx) {
    SearchCtx *sc = (SearchCtx *)vctx;
    Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL, *content = NULL;
    if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(data, "source"), "kind", ""), "user")) {
        content = json_get(data, "content");
    } else if (!strcmp(tp, "assistant/message")) {
        content = json_get(json_get(data, "message"), "content");
    }
    if (content) {
        Buf txt; buf_init(&txt); text_of_json(content, &txt);
        if (txt.data && ascii_strstr_ci(txt.data, sc->needle)) sc->hit = true;
        buf_free(&txt);
    }
    arena_free(&a); return sc->hit ? 1 : 0;
}

int session_find(const char *query, const char *cwd, SessionMeta *out) {
    if (!query || !out) return -1;
    char *q = bs_strdup(query); if (!q) return -1;
    trim_ascii(q); if (!*q) { free(q); return -1; }
    if (strcmp(q, "last") == 0) {
        free(q); SessionMeta *items = NULL; size_t n = 0;
        int rc = (session_list(cwd, cwd == NULL, 1, &items, &n) == 0 && n > 0) ? (*out = items[0], 0) : -1;
        free(items); return rc;
    }

    char dir[PATH_MAX];
    if (find_session_dir_by_id(q, cwd, dir, sizeof(dir))) {
        Buf lpath; buf_init(&lpath); char fname[64]; struct stat st; bool ok = false;
        if (find_best_log(dir, &lpath, fname, sizeof(fname)) && stat(lpath.data, &st) == 0) {
            Arena ta; arena_init(&ta, 4096);
            ok = build_meta_from_cand(lpath.data, fname, stat_mtime_ms(&st),
                                      (uint64_t)st.st_size, load_titles_obj(&ta), out);
            arena_free(&ta);
        }
        buf_free(&lpath);
        if (ok) { free(q); return 0; }
    }

    SessionMeta *all = NULL; size_t n = 0;
    if (session_list(cwd, cwd == NULL, 0, &all, &n) < 0 || n == 0) { free(all); free(q); return -1; }

    size_t qlen = strlen(q); int found_idx = -1, best_tier = 5;
    for (size_t i = 0; i < n; i++) {
        int t = !strcmp(all[i].id, q) ? 0 : !strncmp(all[i].id, q, qlen) ? 1 : !strcasecmp(all[i].title, q) ? 2
              : !strncasecmp(all[i].title, q, qlen) ? 3
              : (ascii_strstr_ci(all[i].title, q) || ascii_strstr_ci(all[i].first_prompt, q)) ? 4 : 5;
        if (t < best_tier) { best_tier = t; found_idx = (int)i; if (t == 0) break; }
    }
    if (found_idx < 0) {
        Buf hay; buf_init(&hay);
        for (size_t i = 0; i < n && found_idx < 0; i++) {
            buf_clear(&hay); buf_printf(&hay, "%s %s", all[i].title, all[i].first_prompt);
            char *wcopy = bs_strdup(q), *sp = NULL; bool all_ok = true;
            for (char *tok = strtok_r(wcopy, " \t\r\n", &sp); tok; tok = strtok_r(NULL, " \t\r\n", &sp)) {
                if (!ascii_strstr_ci(hay.data, tok)) { all_ok = false; break; }
            }
            free(wcopy); if (all_ok) found_idx = (int)i;
        }
        buf_free(&hay);
    }
    for (size_t i = 0; i < n && found_idx < 0; i++) {
        SearchCtx sc = { q, false }; (void)session_stream_events(all[i].file, event_search_cb, &sc);
        if (sc.hit) found_idx = (int)i;
    }
    if (found_idx >= 0) *out = all[found_idx];
    free(all); free(q);
    return found_idx >= 0 ? 0 : -1;
}

int session_rename(const char *id, const char *title) {
    if (!id || !*id) return -1;
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 4096);
    Json *obj = load_titles_obj(&a); if (!obj) obj = json_new_obj(&a);
    if (!title || !*title) {
        if (!json_get(obj, id)) { arena_free(&a); return 0; }
        json_obj_del(obj, id);
    } else {
        json_obj_set(&a, obj, id, json_new_str(&a, title));
    }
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
            buf_clear(&sub); buf_printf(&sub, "%s/%s", path, de->d_name);
            sum += walk_path_tree(sub.data, remove_tree);
        }
        buf_free(&sub); closedir(dp);
    }
    if (remove_tree) (void)rmdir(path);
    return sum;
}

int session_delete(const char *id, const char *cwd) {
    if (!valid_session_id(id)) return -1;
    char dir[PATH_MAX], root[PATH_MAX], nroot[PATH_MAX], ndir[PATH_MAX];
    if (!find_session_dir_by_id(id, cwd, dir, sizeof(dir)) &&
        !(cwd && find_session_dir_by_id(id, NULL, dir, sizeof(dir)))) return -1;
    sessions_root(root, sizeof(root)); norm_path(root, nroot, sizeof(nroot)); norm_path(dir, ndir, sizeof(ndir));
    size_t rlen = strlen(nroot);
    if (strncmp(ndir, nroot, rlen) != 0 || ndir[rlen] != '/') return -1;

    Buf trash; buf_init(&trash);
    buf_printf(&trash, "%s/.deleting-%d-%llu-%s", root, (int)getpid(), (unsigned long long)now_ms(), id);
    int rc = rename(dir, trash.data);
    if (rc != 0 && errno != ENOENT) { buf_free(&trash); return -1; }
    if (rc == 0) (void)walk_path_tree(trash.data, true);
    buf_free(&trash);

    char *slash = strrchr(dir, '/');
    if (slash && slash > dir) { *slash = '\0'; (void)rmdir(dir); }
    (void)session_rename(id, ""); return 0;
}

/* ---------- Export, Usage & Disk Usage ---------- */

static int resolve_session_ref(const char *id, const char *cwd, SessionMeta *out) {
    if (!id || !*id || strcmp(id, "last") == 0) return session_find("last", cwd, out);
    return (session_find(id, cwd, out) == 0 || (cwd && session_find(id, NULL, out) == 0)) ? 0 : -1;
}
typedef struct { Arena *a; Json *header; Json *events; } ExportCollect;
static int collect_events_cb(const char *line, size_t len, void *vctx) {
    ExportCollect *ec = (ExportCollect *)vctx; Json *val = json_parse(ec->a, line, len, NULL, 0);
    if (!val || val->kind != J_OBJ) return 0;
    if (!ec->header && ec->events->u.arr.len == 0 && !strcmp(json_str(val, "type", ""), "session")) ec->header = val;
    else json_arr_push(ec->a, ec->events, val);
    return 0;
}
static void format_started_stamp(const Json *hdr, char *out, size_t cap) {
    out[0] = '\0'; const Json *cv = json_get(hdr, "createdAt");
    if (cv && cv->kind == J_NUM) {
        time_t sec = (time_t)(cv->u.num / 1000.0); struct tm ltm;
        if (localtime_r(&sec, &ltm)) strftime(out, cap, "%Y-%m-%d %H:%M:%S %Z", &ltm);
    } else if (cv && cv->kind == J_STR && cv->u.str.s) { snprintf(out, cap, "%s", cv->u.str.s); }
}
static void append_fenced_trunc(Buf *out, const Buf *body) {
    if (body->data && body->len > 0) buf_push(out, body->data, body->len > 4000 ? 4000 : body->len);
    buf_puts(out, "\n```\n\n");
}

int session_export(const char *id, const char *cwd, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;

    Arena a; arena_init(&a, 16384); ExportCollect ec = { &a, NULL, json_new_arr(&a) };
    if (session_stream_events(meta.file, collect_events_cb, &ec) < 0) { arena_free(&a); return -1; }
    if (!ec.header) ec.header = json_new_obj(&a);
    if (as_json) {
        Json *root = json_new_obj(&a);
        json_obj_set(&a, root, "header", ec.header); json_obj_set(&a, root, "events", ec.events);
        json_write(out, root); buf_push_c(out, '\n'); arena_free(&a); return 0;
    }
    size_t n_ev = ec.events->u.arr.len, n_failed = 0; int64_t *failed = calloc(n_ev + 1, sizeof(*failed));
    for (size_t i = 0; i < n_ev; i++) {
        const Json *ev = ec.events->u.arr.items[i], *d = json_get(ev, "data");
        if (!strcmp(json_str(ev, "type", ""), "turn/end") && d &&
            strcmp(json_str(json_get(d, "reason"), "kind", ""), "completed") != 0) {
            int64_t t = json_i64(d, "turn", -1); if (t >= 0 && failed) failed[n_failed++] = t;
        }
    }
    char started[64]; format_started_stamp(ec.header, started, sizeof(started));
    buf_printf(out, "# %s\n\n- session: %s\n- cwd: %s\n- started: %s\n\n", meta.title, meta.id, meta.cwd, started);
    int64_t cur_turn = 0; Buf tmp; buf_init(&tmp);
    for (size_t i = 0; i < n_ev; i++) {
        const Json *ev = ec.events->u.arr.items[i], *d = json_get(ev, "data");
        const char *tp = json_str(ev, "type", "");
        if (!strcmp(tp, "turn/start") && d) { int64_t t = json_i64(d, "turn", -1); if (t >= 0) cur_turn = t; }
        for (size_t k = 0; k < n_failed; k++) { if (failed[k] == cur_turn) { d = NULL; break; } }
        if (!d) continue;
        if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(d, "source"), "kind", ""), "user") &&
            json_get(d, "content")) {
            buf_clear(&tmp); text_of_json(json_get(d, "content"), &tmp);
            buf_printf(out, "## User\n\n%s\n\n", tmp.data ? tmp.data : "");
        } else if (!strcmp(tp, "assistant/message")) {
            const Json *msg = json_get(d, "message"), *c = json_get(msg, "content");
            if (!c) continue;
            buf_clear(&tmp); text_of_json(c, &tmp); if (tmp.data) trim_ascii(tmp.data);
            if (tmp.data && *tmp.data) {
                const char *mdl = json_str(json_get(msg, "source"), "model", "");
                if (*mdl) buf_printf(out, "## Assistant (%s)\n\n%s\n\n", mdl, tmp.data);
                else buf_printf(out, "## Assistant\n\n%s\n\n", tmp.data);
            }
            for (size_t j = 0; c->kind == J_ARR && j < c->u.arr.len; j++) {
                const Json *it = c->u.arr.items[j]; const char *ct = json_str(it, "type", "");
                if (strcmp(ct, "toolCall") != 0 && strcmp(ct, "tool_call") != 0) continue;
                const char *tname = json_str(it, "name", "");
                if (!*tname) tname = json_str(it, "toolName", "tool");
                const Json *args = json_get(it, "arguments"); if (!args) args = json_get(it, "input");
                buf_clear(&tmp); if (args) json_write(&tmp, args); else buf_puts(&tmp, "{}");
                buf_printf(out, "### Tool call: %s\n\n```json\n", tname); append_fenced_trunc(out, &tmp);
            }
        } else if (!strcmp(tp, "tool/result") && json_get(d, "message")) {
            const Json *msg = json_get(d, "message"); buf_clear(&tmp); text_of_json(json_get(msg, "content"), &tmp);
            buf_printf(out, "### Tool result%s\n\n```\n", json_bool(msg, "isError", false) ? " (error)" : "");
            append_fenced_trunc(out, &tmp);
        }
    }
    buf_free(&tmp); free(failed); arena_free(&a); return 0;
}

typedef struct { size_t turn; uint64_t input, output, total; char **models; size_t n_models; } TurnUsage;
typedef struct { TurnUsage *rows; size_t n_rows, cap_rows; } UsageAccum;

static const Json *last_stream_usage_json(const Json *stream) {
    for (size_t i = (stream && stream->kind == J_ARR) ? stream->u.arr.len : 0; i > 0; i--) {
        const Json *chunk = json_get(stream->u.arr.items[i - 1], "chunk");
        if (!strcmp(json_str(chunk, "type", ""), "usage")) return json_get(chunk, "usage");
    }
    return NULL;
}

static int usage_event_cb(const char *line, size_t len, void *vctx) {
    UsageAccum *ua = (UsageAccum *)vctx;
    Arena a; arena_init(&a, 4096); int rc = 0;
    Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    if (strcmp(tp, "assistant/message") != 0 && strcmp(tp, "assistant/attempt") != 0) goto done;

    const Json *d = json_get(ev, "data"), *u = json_get(d, "usage");
    if (!u && d) u = last_stream_usage_json(json_get(d, "stream"));
    if (!u) goto done;

    size_t tnum = (size_t)json_i64(d, "turn", 0);
    uint64_t inp = (uint64_t)json_i64(u, "inputTokens", 0), outp = (uint64_t)json_i64(u, "outputTokens", 0);
    int64_t tot_raw = json_i64(u, "totalTokens", -1);
    uint64_t tot = tot_raw >= 0 ? (uint64_t)tot_raw : (inp + outp);

    TurnUsage *row = NULL;
    for (size_t i = 0; i < ua->n_rows && !row; i++) { if (ua->rows[i].turn == tnum) row = &ua->rows[i]; }
    if (!row) {
        if (ua->n_rows == ua->cap_rows) {
            size_t nc = ua->cap_rows ? ua->cap_rows * 2 : 16;
            TurnUsage *nr = realloc(ua->rows, nc * sizeof(*nr));
            if (!nr) { rc = -1; goto done; }
            ua->rows = nr; ua->cap_rows = nc;
        }
        row = &ua->rows[ua->n_rows++]; memset(row, 0, sizeof(*row)); row->turn = tnum;
    }
    row->input += inp; row->output += outp; row->total += tot;

    const char *mdl = json_str(json_get(json_get(d, "message"), "source"), "model", "");
    if (*mdl) {
        bool seen = false;
        for (size_t k = 0; k < row->n_models && !seen; k++) seen = (strcmp(row->models[k], mdl) == 0);
        if (!seen) {
            char **nm = realloc(row->models, (row->n_models + 1) * sizeof(*nm));
            if (nm) { row->models = nm; row->models[row->n_models++] = bs_strdup(mdl); }
        }
    }
done:
    arena_free(&a); return rc;
}

static int cmp_turn_usage(const void *pa, const void *pb) {
    const TurnUsage *a = (const TurnUsage *)pa, *b = (const TurnUsage *)pb;
    return (a->turn > b->turn) - (a->turn < b->turn);
}

int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;
    UsageAccum ua = {0}; int rc = session_stream_events(meta.file, usage_event_cb, &ua);
    if (rc == 0 && ua.n_rows > 1) qsort(ua.rows, ua.n_rows, sizeof(*ua.rows), cmp_turn_usage);
    uint64_t sum_in = 0, sum_out = 0, sum_tot = 0; size_t matched = 0;
    for (size_t i = 0; i < ua.n_rows; i++) {
        if (turn_filter >= 0 && (long)ua.rows[i].turn != turn_filter) continue;
        matched++; sum_in += ua.rows[i].input; sum_out += ua.rows[i].output; sum_tot += ua.rows[i].total;
    }
    if (rc == 0 && turn_filter >= 0 && matched == 0) rc = -1;
    if (rc != 0) goto cleanup;
    if (as_json) {
        buf_push_c(out, '{'); json_str_kv(out, "session_id", meta.id, false);
        json_str_kv(out, "title", meta.title, true); buf_puts(out, ",\"turns\":[");
        bool first = true;
        for (size_t i = 0; i < ua.n_rows; i++) {
            const TurnUsage *r = &ua.rows[i];
            if (turn_filter >= 0 && (long)r->turn != turn_filter) continue;
            if (!first) buf_push_c(out, ',');
            first = false;
            buf_printf(out, "{\"turn\":%zu,\"input\":%llu,\"output\":%llu,\"total\":%llu,\"models\":[",
                       r->turn, (unsigned long long)r->input,
                       (unsigned long long)r->output, (unsigned long long)r->total);
            for (size_t k = 0; k < r->n_models; k++) {
                if (k > 0) buf_push_c(out, ',');
                buf_push_c(out, '"'); json_escape_append(out, r->models[k], strlen(r->models[k])); buf_push_c(out, '"');
            }
            buf_puts(out, "]}");
        }
        buf_printf(out, "],\"input\":%llu,\"output\":%llu,\"total\":%llu}\n",
                   (unsigned long long)sum_in, (unsigned long long)sum_out, (unsigned long long)sum_tot);
    } else {
        buf_printf(out, "session: %s (%s)\n", meta.id, meta.title);
        for (size_t i = 0; i < ua.n_rows; i++) {
            const TurnUsage *r = &ua.rows[i];
            if (turn_filter < 0 || (long)r->turn == turn_filter)
                buf_printf(out, "  turn %zu: in=%llu out=%llu total=%llu\n", r->turn,
                           (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->total);
        }
        buf_printf(out, "total: in=%llu out=%llu total=%llu\n",
                   (unsigned long long)sum_in, (unsigned long long)sum_out, (unsigned long long)sum_tot);
    }
cleanup:
    for (size_t i = 0; i < ua.n_rows; i++) str_list_free(ua.rows[i].models, ua.rows[i].n_models);
    free(ua.rows); return rc;
}

void bs_disk_usage_report(bool as_json, Buf *out) {
    if (!out) return;
    BsPaths p; bs_paths_get(&p); char sroot[PATH_MAX], hdir[PATH_MAX + 16];
    sessions_root(sroot, sizeof(sroot)); resolve_harness_dir(&p, true, hdir, sizeof(hdir));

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
            buf_push_c(out, '{'); json_str_kv(out, "area", areas[i], false); json_str_kv(out, "path", path, true);
            buf_printf(out, ",\"bytes\":%llu}", (unsigned long long)bytes);
        } else {
            buf_printf(out, "%-14s %12llu  %s\n", areas[i], (unsigned long long)bytes, path);
        }
    }
    if (as_json) buf_puts(out, "]\n");
}
