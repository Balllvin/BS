#include "bs_agent.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#define BS_OS "darwin"
#else
#define BS_OS "linux"
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
#define BS_ARCH "arm64"
#define BS_ARCH_ALT "aarch64"
#else
#define BS_ARCH "x86_64"
#define BS_ARCH_ALT "amd64"
#endif
#define UPD_TTL_MS 86400000ULL

typedef struct { uint64_t v[3]; const char *pre; size_t plen; } SemVer;

static const char *env2(const char *a, const char *b) {
    const char *v = getenv(a);
    return (v && *v) ? v : ((b && (v = getenv(b)) && *v) ? v : NULL);
}

static bool parse_semver(const char *s, SemVer *o) {
    if (!s) return false;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == 'v' || *s == 'V') s++;
    const char *plus = strchr(s, '+'), *end = plus ? plus : s + strlen(s), *p = s;
    while (end > s && isspace((unsigned char)end[-1])) end--;
    for (int i = 0; i < 3; i++) {
        char *ep = NULL; errno = 0;
        if (p >= end || !isdigit((unsigned char)*p)) return false;
        o->v[i] = strtoull(p, &ep, 10);
        if (errno || ep == p || ep > end || (i < 2 && (ep >= end || *ep != '.'))) return false;
        p = ep + (i < 2);
    }
    o->pre = (p < end && *p == '-') ? p + 1 : NULL;
    o->plen = o->pre ? (size_t)(end - o->pre) : 0;
    if (p < end && (!o->pre || !o->plen)) return false;
    for (size_t i = 0, seg = 0; o->pre && i <= o->plen; i++)
        if (i == o->plen || o->pre[i] == '.') { if (i == seg) return false; seg = i + 1; }
        else if (!isalnum((unsigned char)o->pre[i]) && o->pre[i] != '-') return false;
    return true;
}

static int semver_cmp(const char *a, const char *b) {
    SemVer x, y; bool va = parse_semver(a, &x), vb = parse_semver(b, &y);
    if (!va || !vb) return (va == vb) ? 0 : (va ? 1 : -1);
    for (int i = 0; i < 3; i++) if (x.v[i] != y.v[i]) return x.v[i] < y.v[i] ? -1 : 1;
    if (!x.pre || !y.pre) return (!x.pre && !y.pre) ? 0 : (x.pre ? -1 : 1);
    for (size_t ia = 0, ib = 0; ia < x.plen && ib < y.plen; ) {
        size_t ea = ia, eb = ib;
        while (ea < x.plen && x.pre[ea] != '.') ea++;
        while (eb < y.plen && y.pre[eb] != '.') eb++;
        size_t la = ea - ia, lb = eb - ib;
        bool ina = strspn(x.pre + ia, "0123456789") >= la;
        bool inb = strspn(y.pre + ib, "0123456789") >= lb;
        int r = (ina != inb) ? (ina ? -1 : 1) : 0;
        if (!r && ina) {
            uint64_t na = strtoull(x.pre + ia, NULL, 10), nb = strtoull(y.pre + ib, NULL, 10);
            r = (na < nb) ? -1 : (na > nb) ? 1 : 0;
        }
        if (!r && !ina) {
            r = memcmp(x.pre + ia, y.pre + ib, la < lb ? la : lb);
            if (!r && la != lb) r = la < lb ? -1 : 1;
        }
        if (r) return r;
        ia = ea + 1; ib = eb + 1;
        if (ia >= x.plen || ib >= y.plen) return (ia < x.plen) ? 1 : (ib < y.plen) ? -1 : 0;
    }
    return 0;
}

static const char *update_repo(char *b, size_t cap) {
    const char *e = env2("BSCODE_UPDATE_REPO", NULL);
    snprintf(b, cap, "%s", e ? e : BS_UPDATE_REPO); trim_ascii(b);
    const char *sl = strchr(b, '/');
    if (!sl || sl == b || !sl[1] || strchr(sl + 1, '/')) return NULL;
    for (const char *c = b; *c; c++)
        if (*c != '/' && !isalnum((unsigned char)*c) && *c != '_' && *c != '.' && *c != '-') return NULL;
    return b;
}

static bool is_beta(const BsConfig *cfg) {
    const char *raw = env2("BSCODE_UPDATE_CHANNEL", NULL);
    return strcasecmp(raw ? raw : (cfg && cfg->update_channel ? cfg->update_channel : "stable"), "beta") == 0;
}

static bool get_exe_path(char *out, size_t cap) {
#ifdef __APPLE__
    uint32_t sz = (uint32_t)cap;
    return _NSGetExecutablePath(out, &sz) == 0 || find_in_path(BS_COMMAND, out, cap);
#else
    ssize_t n = readlink("/proc/self/exe", out, cap - 1);
    return (n > 0) ? (out[n] = '\0', true) : find_in_path(BS_COMMAND, out, cap);
#endif
}

static int run_cmd(char *const argv[], bool no_upd_env, int to_ms, Buf *out) {
    int pfd[2] = { -1, -1 }; if (out && pipe(pfd) != 0) return -1;
    if (out) { (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC); (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC); }
    pid_t pid = fork(); if (pid < 0) { if (out) { close(pfd[0]); close(pfd[1]); } return -1; }
    if (pid == 0) {
        (void)setpgid(0, 0);
        if (out) { dup2(pfd[1], STDOUT_FILENO); close(pfd[0]); close(pfd[1]); }
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (!out) dup2(dn, STDOUT_FILENO); dup2(dn, STDERR_FILENO); if (dn > 2) close(dn); }
        if (no_upd_env) setenv("BSCODE_NO_UPDATE_CHECK", "1", 1);
        execvp(argv[0], argv); _exit(127);
    }
    (void)setpgid(pid, pid);
    uint64_t dl = now_mono_ms() + (uint64_t)(to_ms > 0 ? to_ms : 30000);
    int st = 0; bool reaped = false;
    if (out) {
        close(pfd[1]); (void)fcntl(pfd[0], F_SETFL, fcntl(pfd[0], F_GETFL, 0) | O_NONBLOCK);
        char b[4096];
        for (;;) {
            uint64_t now = now_mono_ms();
            if (now >= dl) { kill(-pid, SIGKILL); break; }
            struct pollfd pf = { pfd[0], POLLIN, 0 };
            int pr = poll(&pf, 1, (dl - now > (uint64_t)INT_MAX) ? INT_MAX : (int)(dl - now));
            if (pr < 0) { if (errno == EINTR) continue; kill(-pid, SIGKILL); break; }
            if (pr == 0) { kill(-pid, SIGKILL); break; }
            ssize_t r = read(pfd[0], b, sizeof(b));
            if (r > 0) { if (out->len < (4U << 20)) buf_push(out, b, (size_t)r); }
            else if (r == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) break;
        }
        close(pfd[0]);
    } else {
        while (!(reaped = (waitpid(pid, &st, WNOHANG) == pid))) {
            if (now_mono_ms() >= dl) { kill(-pid, SIGKILL); break; }
            struct pollfd pf = { -1, 0, 0 }; (void)poll(&pf, 0, 20);
        }
    }
    if (!reaped) while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static bool parse_sums_line(char *ln, char hex_out[65], char **name_out) {
    char *sp = strpbrk(ln, " \t");
    if (!sp || (size_t)(sp - ln) != 64) return false;
    *sp++ = '\0'; while (*sp == ' ' || *sp == '\t' || *sp == '*') sp++; trim_ascii(sp);
    if (!*sp) return false;
    memcpy(hex_out, ln, 65); *name_out = sp; return true;
}

static Json *fetch_releases(Arena *a, int to_ms, char *via, size_t vcap, char *err, size_t ecap) {
    const char *ld = env2("BSCODE_ASSETS", "BSCODE_UPDATE_STAGE_DIR");
    if (ld) {
        Buf p, raw, jb; buf_init(&p); buf_init(&raw); buf_init(&jb);
        buf_printf(&p, "%s/releases.json", ld);
        Json *arr = (read_file_buf(p.data, 4U << 20, &raw) == 0) ? json_parse(a, raw.data, raw.len, NULL, 0) : NULL;
        if (!arr || arr->kind != J_ARR) {
            buf_clear(&p); buf_printf(&p, "%s/SHA256SUMS", ld);
            if (read_file_buf(p.data, 256U << 10, &raw) == 0) {
                char ver[64] = BS_VERSION, hx[65]; size_t na = 0; buf_puts(&jb, "[{\"assets\":[");
                for (char *ln = raw.data, *nx, *nm; ln && *ln; ln = nx ? nx + 1 : NULL) {
                    nx = strchr(ln, '\n'); if (nx) *nx = '\0';
                    if (!parse_sums_line(ln, hx, &nm)) continue;
                    buf_printf(&jb, "%s{\"name\":\"", na++ ? "," : "");
                    json_escape_append(&jb, nm, strlen(nm)); buf_puts(&jb, "\"}");
                    const char *d = (!strncmp(nm, "bscode-", 7) && isdigit((unsigned char)nm[7])) ? strchr(nm + 7, '-') : NULL;
                    if (d && (size_t)(d - nm - 7) < sizeof(ver)) {
                        memcpy(ver, nm + 7, (size_t)(d - nm - 7)); ver[d - nm - 7] = '\0';
                    }
                }
                buf_printf(&jb, "],\"tag_name\":\"v%s\",\"version\":\"%s\"}]", ver, ver);
                arr = json_parse(a, jb.data, jb.len, NULL, 0);
            }
        }
        buf_free(&jb); buf_free(&p); buf_free(&raw);
        if (arr && arr->kind == J_ARR) { snprintf(via, vcap, "local"); return arr; }
    }
    char rb[256], url[512], ep[320], auth[512];
    const char *repo = update_repo(rb, sizeof(rb)), *tok = env2("GITHUB_TOKEN", "GH_TOKEN");
    if (!repo) { snprintf(err, ecap, "bad update repo"); return NULL; }
    snprintf(url, sizeof(url), "https://api.github.com/repos/%s/releases?per_page=30", repo);
    for (int pass = 0; pass < 3; pass++) {
        if (pass == 0 && !tok) continue;
        Json *j = NULL; int st = 0;
        if (pass == 1) {
            snprintf(ep, sizeof(ep), "repos/%s/releases?per_page=30", repo);
            char *ga[] = { "gh", "api", ep, NULL }; Buf go; buf_init(&go);
            if (run_cmd(ga, false, to_ms > 0 ? to_ms : 15000, &go) == 0 && go.len) j = json_parse(a, go.data, go.len, NULL, 0);
            buf_free(&go);
        } else {
            if (pass == 0) snprintf(auth, sizeof(auth), "Bearer %s", tok);
            HttpHeader h[2] = { { "Accept", "application/vnd.github+json" }, { "Authorization", auth } };
            HttpResponse hr;
            if (http_request("GET", url, h, pass == 0 ? 2 : 1, NULL, 0, NULL, to_ms, &hr) == 0) {
                if (hr.status >= 200 && hr.status < 300) j = json_parse(a, hr.body.data, hr.body.len, NULL, 0);
                st = hr.status; http_response_free(&hr);
            }
        }
        if (j && j->kind == J_ARR) { snprintf(via, vcap, pass == 0 ? "token" : pass == 1 ? "gh" : "anonymous"); return j; }
        if (st) snprintf(err, ecap, "HTTP %d fetching %s", st, repo);
    }
    if (!err[0]) snprintf(err, ecap, "could not fetch releases for %s", repo);
    return NULL;
}

static const char *rel_ver(const Json *r, char *b, size_t cap) {
    const char *v = json_str(r, "version", NULL);
    if (!v || !*v) v = json_str(r, "tag_name", json_str(r, "tag", ""));
    snprintf(b, cap, "%s", (*v == 'v') ? v + 1 : v); return b;
}

static Json *pick_release(const Json *arr, bool beta, const char *want_ver) {
    Json *best = NULL; char bv[64] = "", vb[64];
    const char *wv = want_ver ? ((*want_ver == 'v') ? want_ver + 1 : want_ver) : NULL;
    for (size_t i = 0; arr && arr->kind == J_ARR && i < arr->u.arr.len; i++) {
        Json *r = arr->u.arr.items[i]; if (!rel_ver(r, vb, sizeof(vb))[0]) continue;
        if (wv) { if (!strcmp(vb, wv)) return r; continue; }
        SemVer sv;
        if (json_bool(r, "draft", false) || !parse_semver(vb, &sv) ||
            (!beta && (json_bool(r, "prerelease", false) || sv.plen > 0))) continue;
        if (!best || semver_cmp(vb, bv) > 0) { best = r; snprintf(bv, sizeof(bv), "%s", vb); }
    }
    return best;
}

static void save_cache(const char *path, uint64_t chk, bool beta, const char *lat,
                       const char *via, uint64_t nat, const char *nv) {
    Buf b; buf_init(&b);
    buf_printf(&b, "{\"checked_at\":%llu,\"channel\":\"%s\"", (unsigned long long)chk, beta ? "beta" : "stable");
    if (lat && *lat) { buf_puts(&b, ",\"latest_version\":"); bs_jstr(&b, lat); }
    if (via && *via) { buf_puts(&b, ",\"via\":"); bs_jstr(&b, via); }
    if (nat > 0) buf_printf(&b, ",\"notified_at\":%llu", (unsigned long long)nat);
    if (nv && *nv) { buf_puts(&b, ",\"notified_version\":"); bs_jstr(&b, nv); }
    buf_push_c(&b, '}'); (void)write_atomic(path, b.data, b.len, 0600); buf_free(&b);
}

void update_check_notice(const BsConfig *cfg, Buf *out_line) {
    if (!out_line) return;
    buf_clear(out_line);
    const char *dis = env2("BSCODE_NO_UPDATE_CHECK", "BS_NO_UPDATE_CHECK");
    if ((cfg && !cfg->update_check) || (dis && strcmp(dis, "0") && strcasecmp(dis, "false")) || env2("CI", NULL)) return;
    BsPaths bp; bs_paths_get(&bp); bool beta = is_beta(cfg), stale = true;
    uint64_t now = now_ms(), chk = 0, nat = 0; char lat[64] = "", nv[64] = "", via[32] = "", err[128] = "";
    Arena a; arena_init(&a, 8192); Buf raw; buf_init(&raw);
    Json *c = (read_file_buf(bp.update_cache, 65536, &raw) == 0) ? json_parse(&a, raw.data, raw.len, NULL, 0) : NULL;
    buf_free(&raw);
    if (c && c->kind == J_OBJ) {
        chk = (uint64_t)json_num(c, "checked_at", 0); nat = (uint64_t)json_num(c, "notified_at", 0);
        snprintf(lat, sizeof(lat), "%s", json_str(c, "latest_version", ""));
        snprintf(nv, sizeof(nv), "%s", json_str(c, "notified_version", ""));
        snprintf(via, sizeof(via), "%s", json_str(c, "via", ""));
        stale = strcmp(json_str(c, "channel", "stable"), beta ? "beta" : "stable") != 0 ||
                now < chk || (now - chk) > UPD_TTL_MS;
    }
    if (stale && (env2("BSCODE_ASSETS", "BSCODE_UPDATE_STAGE_DIR") || env2("GITHUB_TOKEN", "GH_TOKEN") || tls_available())) {
        Json *best = pick_release(fetch_releases(&a, 2500, via, sizeof(via), err, sizeof(err)), beta, NULL);
        if (best) rel_ver(best, lat, sizeof(lat));
        chk = now; save_cache(bp.update_cache, chk, beta, lat, via, nat, nv);
    }
    arena_free(&a);
    if (!lat[0] || semver_cmp(lat, BS_VERSION) <= 0 ||
        (nat > 0 && now >= nat && (now - nat) < UPD_TTL_MS && !strcmp(nv, lat))) return;
    save_cache(bp.update_cache, chk, beta, lat, via, now, lat);
    buf_printf(out_line, "%s %s is available (you have %s) · run `%s update`", BS_NAME, lat, BS_VERSION, BS_COMMAND);
}

static int fetch_asset(const Json *rel, const char *name, const char *dir, const char *via, char *out_p, size_t cap) {
    snprintf(out_p, cap, "%s/%s", dir, name);
    const char *tag = json_str(rel, "tag_name", json_str(rel, "tag", ""));
    if (!strcmp(via, "local")) {
        const char *ld = env2("BSCODE_ASSETS", "BSCODE_UPDATE_STAGE_DIR");
        Buf src, data; buf_init(&src); buf_init(&data);
        buf_printf(&src, "%s/%s/%s", ld, tag, name);
        if (read_file_buf(src.data, 64U << 20, &data) != 0) { buf_clear(&src); buf_printf(&src, "%s/%s", ld, name); }
        int rc = (data.len || read_file_buf(src.data, 64U << 20, &data) == 0)
               ? write_atomic(out_p, data.data, data.len, 0644) : -1;
        buf_free(&src); buf_free(&data); return rc;
    }
    if (!strcmp(via, "gh")) {
        char rb[256];
        char *av[] = {
            "gh", "release", "download", (char *)tag, "-R", (char *)update_repo(rb, sizeof(rb)),
            "-p", (char *)name, "-D", (char *)dir, "--clobber", NULL
        };
        return run_cmd(av, false, 120000, NULL) == 0 ? 0 : -1;
    }
    Json *assets = json_get(rel, "assets");
    for (size_t i = 0; assets && assets->kind == J_ARR && i < assets->u.arr.len; i++) {
        Json *ao = assets->u.arr.items[i]; if (strcmp(json_str(ao, "name", ""), name) != 0) continue;
        const char *tok = !strcmp(via, "token") ? env2("GITHUB_TOKEN", "GH_TOKEN") : NULL;
        const char *url = (tok && *json_str(ao, "url", "")) ? json_str(ao, "url", "")
                                                             : json_str(ao, "browser_download_url", "");
        char auth[512]; HttpHeader h[2] = { { "Accept", "application/octet-stream" }, { "Authorization", auth } };
        if (tok) snprintf(auth, sizeof(auth), "Bearer %s", tok);
        return *url ? http_download_file(url, h, tok ? 2 : 1, out_p, 120000, NULL) : -1;
    }
    return -1;
}

static bool install_asset(const Json *target, const char *ver, const char *via, const char *exe) {
    const char *asset = NULL; Json *assets = json_get(target, "assets");
    for (int c = 0; !asset && assets && assets->kind == J_ARR && c < 7; c++) {
        char nm[128];
        const char *arch = (c == 1 || c == 4 || c == 6) ? BS_ARCH_ALT : BS_ARCH, *ext = c < 3 ? ".tar.gz" : "";
        snprintf(nm, sizeof(nm), (c == 2 || c >= 5) ? "bscode-%s-%s%s" : "bscode-%s-%s-%s%s",
                 (c == 2 || c >= 5) ? BS_OS : ver, (c == 2 || c >= 5) ? arch : BS_OS,
                 (c == 2 || c >= 5) ? ext : arch, (c == 2 || c >= 5) ? "" : ext);
        for (size_t i = 0; i < assets->u.arr.len; i++)
            if (!strcmp(json_str(assets->u.arr.items[i], "name", ""), nm)) {
                asset = json_str(assets->u.arr.items[i], "name", ""); break;
            }
    }
    char wdir[64] = "/tmp/bscode-upd-XXXXXX", sums_p[256] = "", bin_p[256] = "",
         unp_d[256], staged[300], want[65] = "", got[65] = "", hx[65];
    if (!asset || !mkdtemp(wdir)) return false;
    bool ok = !fetch_asset(target, "SHA256SUMS", wdir, via, sums_p, sizeof(sums_p)) &&
              !fetch_asset(target, asset, wdir, via, bin_p, sizeof(bin_p));
    if (ok) {
        Buf sb; buf_init(&sb);
        if (read_file_buf(sums_p, 256U << 10, &sb) == 0)
            for (char *ln = sb.data, *nx, *nm; ln && *ln; ln = nx ? nx + 1 : NULL) {
                nx = strchr(ln, '\n'); if (nx) *nx = '\0';
                if (parse_sums_line(ln, hx, &nm) && !strcmp(nm, asset)) { memcpy(want, hx, 65); break; }
            }
        buf_free(&sb); ok = want[0] && sha256_file_hex(bin_p, got) == 0 && ct_eq(want, got);
    }
    if (ok) {
        if (strlen(asset) > 7 && !strcmp(asset + strlen(asset) - 7, ".tar.gz")) {
            snprintf(unp_d, sizeof(unp_d), "%s/unpack", wdir); ensure_dir_p(unp_d, 0755);
            char *tav[] = { "tar", "-xzf", bin_p, "-C", unp_d, NULL };
            ok = run_cmd(tav, false, 30000, NULL) == 0; snprintf(staged, sizeof(staged), "%s/bscode", unp_d);
        } else snprintf(staged, sizeof(staged), "%s", bin_p);
    }
    struct stat sst;
    if (ok) ok = (lstat(staged, &sst) == 0 && S_ISREG(sst.st_mode));
    if (ok) {
        chmod(staged, 0755); char *smv[] = { staged, "--version", NULL };
        Buf tmp, data; buf_init(&tmp); buf_init(&data); const char *sl = strrchr(exe, '/');
        if (sl) buf_printf(&tmp, "%.*s/.bscode.new.%d", (int)(sl - exe), exe, (int)getpid());
        else buf_printf(&tmp, ".bscode.new.%d", (int)getpid());
        ok = run_cmd(smv, true, 10000, NULL) == 0 && read_file_buf(staged, 64U << 20, &data) == 0 &&
             write_atomic(tmp.data, data.data, data.len, 0755) == 0 && rename(tmp.data, exe) == 0;
        if (!ok) unlink(tmp.data);
        buf_free(&tmp); buf_free(&data);
    }
    char *rmv[] = { "rm", "-rf", wdir, NULL }; run_cmd(rmv, false, 10000, NULL);
    return ok;
}

int update_cli(int argc, char **argv, const BsConfig *cfg) {
    bool check = false, as_json = false, force = false, verify = false;
    int ch_ovr = -1; const char *want_v = NULL;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--check")) check = true; else if (!strcmp(argv[i], "--json")) as_json = true;
        else if (!strcmp(argv[i], "--force")) force = true; else if (!strcmp(argv[i], "--alpha")) ch_ovr = 1;
        else if (!strcmp(argv[i], "--stable")) ch_ovr = 0; else if (!strcmp(argv[i], "--verify")) verify = true;
        else if (!strcmp(argv[i], "--version") && i + 1 < argc) want_v = argv[++i];
        else if (!strncmp(argv[i], "--version=", 10)) want_v = argv[i] + 10;
    }
    char exe[PATH_MAX], hex[65];
    if (verify) {
        if (!get_exe_path(exe, sizeof(exe)) || sha256_file_hex(exe, hex) != 0) return 1;
        if (as_json) {
            Buf jb; buf_init(&jb); buf_puts(&jb, "{\"ok\":true,\"path\":"); bs_jstr(&jb, exe);
            buf_puts(&jb, ",\"sha256\":"); bs_jstr(&jb, hex); buf_puts(&jb, ",\"version\":"); bs_jstr(&jb, BS_VERSION);
            buf_puts(&jb, "}\n"); fputs(jb.data, stdout); buf_free(&jb);
        } else printf("verified binary %s · sha256 %s\n", exe, hex);
        return 0;
    }
    bool beta = (ch_ovr >= 0) ? (ch_ovr == 1) : is_beta(cfg);
    BsPaths bp; bs_paths_get(&bp); Arena a; arena_init(&a, 16384);
    char via[32] = "", err[256] = "", lv[64] = "", rb[256];
    Json *rels = fetch_releases(&a, 10000, via, sizeof(via), err, sizeof(err));
    Json *target = pick_release(rels, beta, want_v);
    if (target) rel_ver(target, lv, sizeof(lv));
    const char *rp = update_repo(rb, sizeof(rb)), *ch_s = beta ? "beta" : "stable";
    if (check) {
        bool avail = target && semver_cmp(lv, BS_VERSION) > 0;
        if (rels) save_cache(bp.update_cache, now_ms(), beta, lv, via, 0, NULL);
        if (as_json) {
            Buf jb; buf_init(&jb);
            buf_puts(&jb, "{\"current_version\":"); bs_jstr(&jb, BS_VERSION);
            buf_puts(&jb, ",\"latest_version\":"); bs_jstr_or_null(&jb, lv);
            buf_printf(&jb, ",\"update_available\":%s,\"channel\":", avail ? "true" : "false"); bs_jstr(&jb, ch_s);
            buf_puts(&jb, ",\"repo\":"); bs_jstr(&jb, rp ? rp : "");
            buf_puts(&jb, ",\"error\":"); bs_jstr_or_null(&jb, err); buf_puts(&jb, "}\n");
            fputs(jb.data, stdout); buf_free(&jb);
        }
        else if (err[0] && !rels) printf("%s v%s [%s]\nUpdate check failed: %s\n", BS_NAME, BS_VERSION, ch_s, err);
        else printf(avail ? "A new version of %s is available: %s -> %s [%s]\nRun `%s update` to install it.\n"
                          : "%s v%s (latest: %s) [%s] · up to date\n", BS_NAME, BS_VERSION, lv[0]?lv:"none", ch_s, BS_COMMAND);
        arena_free(&a); return (err[0] && !rels) ? 1 : 0;
    }
    if (!target || (!force && !want_v && semver_cmp(lv, BS_VERSION) <= 0)) {
        if (!target) fprintf(stderr, "update failed: %s\n", err[0] ? err : "no matching release");
        else printf("Already up to date (%s, latest %s: %s).\n", BS_VERSION, ch_s, lv);
        arena_free(&a); return target ? 0 : 1;
    }
    if (!get_exe_path(exe, sizeof(exe)) || !install_asset(target, lv, via, exe)) {
        fprintf(stderr, "update failed: asset download, checksum, or smoke test failed\n");
        arena_free(&a); return 1;
    }
    save_cache(bp.update_cache, now_ms(), beta, lv, via, 0, NULL);
    if (as_json) printf("{\"updated\":true,\"from\":\"%s\",\"to\":\"%s\"}\n", BS_VERSION, lv);
    else printf("%s %s -> %s · updated · https://github.com/%s/releases/tag/%s\n",
                BS_NAME, BS_VERSION, lv, rp ? rp : BS_UPDATE_REPO, json_str(target, "tag_name", lv));
    arena_free(&a); return 0;
}

static void doc_row(Buf *jb, bool as_json, bool ok, const char *chk, const char *det) {
    if (!as_json) { printf("%-4s %-16s %s\n", ok ? "ok" : "NO", chk, det); return; }
    buf_printf(jb, "%s{\"ok\":%s,\"check\":\"%s\",\"detail\":\"", jb->len > 1 ? "," : "", ok ? "true" : "false", chk);
    json_escape_append(jb, det, strlen(det)); buf_puts(jb, "\"}");
}

int doctor_cli(const BsConfig *cfg, bool as_json) {
    Buf jb; buf_init(&jb); if (as_json) buf_push_c(&jb, '[');
    char exe[PATH_MAX], det[PATH_MAX + 64], bw[PATH_MAX];
    snprintf(det, sizeof(det), "%s %s (%s)", BS_NAME, BS_VERSION, get_exe_path(exe, sizeof(exe)) ? exe : "unknown");
    doc_row(&jb, as_json, true, "runtime", det);
    doc_row(&jb, as_json, zstd_available(), "zstd", zstd_available() ? "libzstd available" : "libzstd unavailable");
    doc_row(&jb, as_json, tls_available(), "tls", tls_available() ? "OpenSSL TLS available" : "OpenSSL TLS unavailable");
    const char *prov = (cfg && cfg->provider) ? cfg->provider : "openrouter";
    char *k = get_api_key(cfg, prov); snprintf(det, sizeof(det), "%s: %s", prov, k ? "key ok" : "key missing");
    doc_row(&jb, as_json, k != NULL, "api_key", det); free(k);
#ifdef __APPLE__
    bool sb = access("/usr/bin/sandbox-exec", X_OK) == 0;
    doc_row(&jb, as_json, sb, "sandbox", sb ? "/usr/bin/sandbox-exec" : "sandbox-exec missing");
#else
    bool sb = find_in_path("bwrap", bw, sizeof(bw));
    doc_row(&jb, as_json, sb, "sandbox", sb ? bw : "bwrap not found in PATH");
#endif
    for (size_t i = 0; cfg && i < cfg->n_mcp_servers; i++) {
        const McpServerConfig *m = &cfg->mcp_servers[i]; if (!m->enabled) continue;
        bool is_http = (m->kind && !strcmp(m->kind, "http")) || (m->url && m->url[0]);
        bool mok = is_http ? (m->url && m->url[0]) : find_in_path(m->command, bw, sizeof(bw));
        snprintf(det, sizeof(det), "%s: %s", m->name ? m->name : "mcp", mok ? "ok" : (is_http ? "url missing" : "executable not found"));
        doc_row(&jb, as_json, mok, "mcp", det);
    }
    BsPaths bp; bs_paths_get(&bp); struct stat st;
    bool hok = stat(bp.bs_home, &st) == 0 && S_ISDIR(st.st_mode);
    unsigned perm = hok ? (unsigned)(st.st_mode & 0777) : 0;
    if (hok) snprintf(det, sizeof(det), "%s (mode %04o)", bp.bs_home, perm);
    doc_row(&jb, as_json, hok && (perm & 0077) == 0, "bs_home", hok ? det : "missing ~/.bs directory");
    if (as_json) { buf_push_c(&jb, ']'); printf("%s\n", jb.data); }
    buf_free(&jb); return 0;
}

int inspect_cli(const BsConfig *cfg, const char *cwd, bool as_json) {
    ModeId m = parse_mode_id(cfg->mode, NULL);
    bool strict = false;
    SandboxPreset sb = resolve_sandbox_preset(cfg->sandbox, m, &strict);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    discover_skills(cwd, cfg->agents_skills, &sk, &n_sk);
    HiddenPaths hp; hidden_paths_build(cwd, &hp);
    if (as_json) {
        Arena a; arena_init(&a, 4096); Json *o = json_new_obj(&a);
        json_obj_set(&a, o, "cwd", json_new_str(&a, cwd));
        json_obj_set(&a, o, "mode", json_new_str(&a, mode_id_name(m)));
        json_obj_set(&a, o, "sandbox", json_new_str(&a, sandbox_preset_name(sb)));
        json_obj_set(&a, o, "network", json_new_bool(&a, cfg->tool_network && !strict));
        Json *ha = json_new_arr(&a);
        for (size_t i = 0; i < hp.n_paths; i++) json_arr_push(&a, ha, json_new_str(&a, hp.paths[i]));
        json_obj_set(&a, o, "hiddenPaths", ha);
        json_obj_set(&a, o, "mcpCount", json_new_num(&a, (double)cfg->n_mcp_servers));
        json_obj_set(&a, o, "skillCount", json_new_num(&a, (double)n_sk));
        Buf out; buf_init(&out); json_write(&out, o); printf("%s\n", out.data);
        buf_free(&out); arena_free(&a);
    } else {
        printf("cwd: %s\nmode: %s\nsandbox: %s\nnetwork: %s\nhidden paths: %zu\nmcp servers: %zu\nskills: %zu\n",
               cwd, mode_id_name(m), sandbox_preset_name(sb),
               (cfg->tool_network && !strict) ? "on" : "off", hp.n_paths, cfg->n_mcp_servers, n_sk);
    }
    hidden_paths_free(&hp); free_skills(sk, n_sk); return 0;
}
