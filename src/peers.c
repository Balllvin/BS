#include "bs.h"
#include <arpa/inet.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#define PUSH_BATCH_MAX (2U * 1024U * 1024U)

typedef struct { char token[128], fp[65], url[256]; } PeerCred;
typedef struct { uint16_t port; char **models; size_t n_models; } PeerSrv;
typedef struct {
    bool reachable; char target[260], transport[32], os[32], arch[32], version[64], home[PATH_MAX], err[256];
    uint64_t latency_ms; PeerSrv *srvs; size_t n_srvs;
} PeerProbe;
typedef struct { char id[80], proj[260], fname[64], rel[PATH_MAX], cwd[PATH_MAX]; uint64_t mtime_ms, size; } SyncItem;
typedef struct { pid_t pid; uint16_t port; } TunChild;
typedef struct { TunChild *items; size_t n; } TunnelMgr;

static uint64_t stat_mtime_ms(const struct stat *st) {
#if defined(__APPLE__)
    return (uint64_t)st->st_mtimespec.tv_sec * 1000ULL + (uint64_t)(st->st_mtimespec.tv_nsec / 1000000ULL);
#else
    return (uint64_t)st->st_mtim.tv_sec * 1000ULL + (uint64_t)(st->st_mtim.tv_nsec / 1000000ULL);
#endif
}
static uint32_t get_le32(const unsigned char *p) { return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint64_t get_le64(const unsigned char *p) { uint64_t v = 0; for (int i = 0; i < 8; i++) v |= (uint64_t)p[i] << (i * 8); return v; }
static uint64_t u64_diff(uint64_t a, uint64_t b) { return a > b ? a - b : b - a; }
static void buf_jstr(Buf *b, const char *s) { buf_push_c(b, '"'); json_escape_append(b, s ? s : "", s ? strlen(s) : 0); buf_push_c(b, '"'); }
static void buf_jstr_or_null(Buf *b, const char *s) { if (s && *s) buf_jstr(b, s); else buf_puts(b, "null"); }
static bool valid_peer_name(const char *s) {
    if (!s || !*s || strlen(s) > 32 || s[0] == '-') return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_' && *s != '.') return false;
    return true;
}
static bool valid_ssh_host(const char *s) {
    if (!s || !*s || strlen(s) > 128 || s[0] == '-') return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) if (isspace(*p) || iscntrl(*p) || strchr(";|&`$", *p)) return false;
    return true;
}
static bool is_safe_seg(const char *s) { return s && *s && s[0] != '.' && !strpbrk(s, "/\\\r\n"); }
static Json *read_json_obj(Arena *a, const char *path, size_t max_b) {
    Buf raw; buf_init(&raw); Json *res = NULL; char err[64];
    if (!read_file_buf(path, max_b, &raw) && raw.len) { Json *j = json_parse(a, raw.data, raw.len, err, sizeof(err)); if (j && j->kind == J_OBJ) res = j; }
    buf_free(&raw); return res;
}

static void map_peer_path(const char *raw, const char *from_h, const char *to_h, const Json *pmap, bool invert, char *out, size_t cap) {
    if (!raw || !*raw) { if (cap) out[0] = '\0'; return; }
    if (pmap && pmap->kind == J_OBJ) {
        const char *bs = NULL, *bd = NULL; size_t bl = 0;
        for (size_t i = 0; i < pmap->u.obj.len; i++) {
            Json *v = pmap->u.obj.items[i].val; if (!v || v->kind != J_STR) continue;
            const char *s = invert ? v->u.str.s : pmap->u.obj.items[i].key, *d = invert ? pmap->u.obj.items[i].key : v->u.str.s;
            size_t sl = strlen(s); while (sl > 1 && s[sl - 1] == '/') sl--;
            if (sl > bl && !strncmp(raw, s, sl) && (!raw[sl] || raw[sl] == '/')) { bs = s; bd = d; bl = sl; }
        }
        if (bs && bd) { size_t dl = strlen(bd); while (dl > 1 && bd[dl - 1] == '/') dl--; snprintf(out, cap, "%.*s%s", (int)dl, bd, raw + bl); return; }
    }
    size_t fl = from_h ? strlen(from_h) : 0, tl = to_h ? strlen(to_h) : 0;
    while (fl > 1 && from_h[fl - 1] == '/') fl--;
    while (tl > 1 && to_h[tl - 1] == '/') tl--;
    if (fl && tl && !strncmp(raw, from_h, fl) && (!raw[fl] || raw[fl] == '/')) snprintf(out, cap, "%.*s%s", (int)tl, to_h, raw + fl); else snprintf(out, cap, "%s", raw);
}
static void ssh_ctrl_opt(Buf *out) {
    BsPaths bp; bs_paths_get(&bp); Buf d; buf_init(&d); buf_printf(&d, "%s/cache/ssh", bp.bs_home);
    (void)ensure_dir_p(d.data, 0700); (void)chmod(d.data, 0700); buf_printf(out, "ControlPath=%s/cm-%%C", d.data); buf_free(&d);
}
static int run_proc_io(char *const argv[], const void *in_d, size_t in_l, int to_ms, Buf *out, Buf *err_b) {
    int p_in[2] = {-1, -1}, p_out[2] = {-1, -1}, p_err[2] = {-1, -1};
    if ((in_d && pipe(p_in)) || pipe(p_out) || pipe(p_err)) { for (int i = 0; i < 2; i++) { if (p_in[i] >= 0) close(p_in[i]); if (p_out[i] >= 0) close(p_out[i]); if (p_err[i] >= 0) close(p_err[i]); } return -1; }
    pid_t pid = fork();
    if (pid < 0) { close(p_out[0]); close(p_out[1]); close(p_err[0]); close(p_err[1]); if (in_d) { close(p_in[0]); close(p_in[1]); } return -1; }
    if (!pid) {
        if (in_d) { dup2(p_in[0], 0); close(p_in[0]); close(p_in[1]); } else { int dn = open("/dev/null", O_RDONLY); if (dn >= 0) { dup2(dn, 0); if (dn > 2) close(dn); } }
        dup2(p_out[1], 1); dup2(p_err[1], 2); close(p_out[0]); close(p_out[1]); close(p_err[0]); close(p_err[1]); execvp(argv[0], argv); _exit(127);
    }
    if (in_d) { close(p_in[0]); fcntl(p_in[1], F_SETFL, O_NONBLOCK); }
    close(p_out[1]); close(p_err[1]); fcntl(p_out[0], F_SETFL, O_NONBLOCK); fcntl(p_err[0], F_SETFL, O_NONBLOCK);
    size_t ioff = 0; int fds[3] = {in_d ? p_in[1] : -1, p_out[0], p_err[0]};
    for (uint64_t dl = now_ms() + (uint64_t)(to_ms > 0 ? to_ms : 8000); fds[0] >= 0 || fds[1] >= 0 || fds[2] >= 0;) {
        struct pollfd pf[3]; nfds_t nf = 0; int map[3];
        for (int k = 0; k < 3; k++) if (fds[k] >= 0) { pf[nf] = (struct pollfd){fds[k], k ? POLLIN : POLLOUT, 0}; map[nf++] = k; }
        uint64_t t = now_ms(); if (t >= dl) { kill(pid, SIGKILL); break; }
        int prc = poll(pf, nf, (int)(dl - t)); if (prc <= 0) { if (prc < 0 && errno == EINTR) continue; kill(pid, SIGKILL); break; }
        for (nfds_t i = 0; i < nf; i++) {
            int k = map[i];
            if (!k) { ssize_t w = (ioff < in_l) ? write(fds[0], (const char *)in_d + ioff, in_l - ioff) : 0; if (w > 0) ioff += (size_t)w; if (ioff >= in_l || (w < 0 && errno != EAGAIN && errno != EINTR)) { close(fds[0]); fds[0] = -1; } }
            else { char tmp[8192]; ssize_t n = read(fds[k], tmp, sizeof(tmp)); if (n > 0) buf_push(k == 1 ? out : err_b, tmp, (size_t)n); else if (!n || (n < 0 && errno != EAGAIN && errno != EINTR)) { close(fds[k]); fds[k] = -1; } }
        }
    }
    for (int i = 0; i < 3; i++) if (fds[i] >= 0) close(fds[i]);
    int st = 0; while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static size_t ssh_targets(const BsConfig *cfg, const char *name, const PeerConfig *peer, const char *out[2]) {
    size_t n = 0; const PeerConfig *p = peer ? peer : (cfg && name ? config_find_peer(cfg, name) : NULL);
    if (p) { if (p->ssh && *p->ssh) out[n++] = p->ssh; if (p->fallback_ssh && *p->fallback_ssh && (!n || strcmp(out[0], p->fallback_ssh))) out[n++] = p->fallback_ssh; }
    else if (name && valid_ssh_host(name)) out[n++] = name;
    return n;
}
static int run_ssh(const char *const *targets, size_t nt, const char *rcmd, const void *in_d, size_t in_l, int to_ms, char matched[128], Buf *out, Buf *err_b) {
    Buf cp; buf_init(&cp); ssh_ctrl_opt(&cp); int rc = -1;
    for (size_t i = 0; i < nt; i++) {
        if (!valid_ssh_host(targets[i])) continue;
        buf_clear(out); buf_clear(err_b);
        char *argv[] = {"ssh", "-o", "BatchMode=yes", "-o", "ControlMaster=auto", "-o", "ControlPersist=10m", "-o", cp.data, "-o", "ConnectTimeout=5", (char *)targets[i], (char *)rcmd, NULL};
        if (!run_proc_io(argv, in_d, in_l, to_ms, out, err_b)) { if (matched) snprintf(matched, 128, "%s", targets[i]); rc = 0; break; }
    }
    buf_free(&cp); return rc;
}
static bool resolve_peerd_cred(const char *name, const PeerConfig *peer, PeerCred *out) {
    memset(out, 0, sizeof(*out)); if (!name) return false;
    BsPaths bp; bs_paths_get(&bp); Arena a; arena_init(&a, 4096);
    Json *st = read_json_obj(&a, bp.peer_tokens_file, 1024 * 1024), *ps = st ? json_get(st, "peers") : NULL, *c = ps ? json_get(ps, name) : NULL;
    if (c) { snprintf(out->token, sizeof(out->token), "%s", json_str(c, "token", "")); snprintf(out->fp, sizeof(out->fp), "%s", json_str(c, "fingerprint", "")); snprintf(out->url, sizeof(out->url), "%s", json_str(c, "url", "")); }
    if ((!out->url[0] || !out->fp[0]) && peer && peer->peerd_url && peer->peerd_fingerprint) { snprintf(out->url, sizeof(out->url), "%s", peer->peerd_url); snprintf(out->fp, sizeof(out->fp), "%s", peer->peerd_fingerprint); }
    arena_free(&a); return out->token[0] && out->fp[0] && out->url[0];
}
static int peerd_http(const PeerCred *c, const char *m, const char *path, const void *b, size_t bl, int to, HttpResponse *r) {
    Buf url, auth; buf_init(&url); buf_init(&auth); size_t ul = strlen(c->url); while (ul > 0 && c->url[ul - 1] == '/') ul--;
    buf_printf(&url, "%.*s%s", (int)ul, c->url, path); buf_printf(&auth, "Bearer %s", c->token);
    HttpHeader hdrs[2] = {{"Authorization", auth.data}, {"Content-Type", "application/json"}};
    int rc = http_request(m, url.data, hdrs, b ? 2 : 1, b, bl, c->fp, to, r); buf_free(&url); buf_free(&auth); return rc;
}
static Json *peerd_json(const PeerCred *c, const char *m, const char *p, const void *b, size_t bl, int to, Arena *a) {
    HttpResponse hr; Json *res = NULL; char err[64];
    if (!peerd_http(c, m, p, b, bl, to, &hr) && hr.status >= 200 && hr.status < 300) { Json *j = json_parse(a, hr.body.data, hr.body.len, err, sizeof(err)); if (j && j->kind == J_OBJ) res = j; }
    http_response_free(&hr); return res;
}
static bool peerd_ok(const PeerCred *c, const char *m, const char *p, const void *b, size_t bl, int to) {
    HttpResponse hr; bool ok = !peerd_http(c, m, p, b, bl, to, &hr) && hr.status >= 200 && hr.status < 300; http_response_free(&hr); return ok;
}
static void free_probe(PeerProbe *pr) { for (size_t i = 0; i < pr->n_srvs; i++) str_list_free(pr->srvs[i].models, pr->srvs[i].n_models); free(pr->srvs); pr->srvs = NULL; pr->n_srvs = 0; }
static void parse_probe_json(const Json *v, PeerProbe *pr) {
    if (!v || v->kind != J_OBJ) return;
    snprintf(pr->os, sizeof(pr->os), "%s", json_str(v, "os", "")); snprintf(pr->arch, sizeof(pr->arch), "%s", json_str(v, "arch", ""));
    snprintf(pr->home, sizeof(pr->home), "%s", json_str(v, "home", "")); snprintf(pr->version, sizeof(pr->version), !strncmp(pr->transport, "peerd", 5) ? "BS %s" : "%s", json_str(v, "version", ""));
    Json *arr = json_get(v, "servers"); if (!arr || arr->kind != J_ARR || !arr->u.arr.len) return;
    pr->srvs = calloc(arr->u.arr.len, sizeof(PeerSrv));
    for (size_t i = 0; i < arr->u.arr.len && pr->srvs; i++) {
        Json *it = arr->u.arr.items[i], *ma = json_get(it, "models"); uint16_t port = (uint16_t)json_i64(it, "port", 0);
        if (!port || !ma || ma->kind != J_ARR) continue;
        char **ms = calloc(ma->u.arr.len, sizeof(char *)); size_t nm = 0;
        for (size_t m = 0; m < ma->u.arr.len && ms; m++) if (ma->u.arr.items[m]->kind == J_STR && ma->u.arr.items[m]->u.str.len) ms[nm++] = bs_strdup(ma->u.arr.items[m]->u.str.s);
        pr->srvs[pr->n_srvs++] = (PeerSrv){port, ms, nm};
    }
}
static void probe_peer(const BsConfig *cfg, const char *name, const PeerConfig *peer, PeerProbe *pr) {
    memset(pr, 0, sizeof(*pr)); PeerCred cred; uint64_t t0 = now_ms();
    if (resolve_peerd_cred(name, peer, &cred)) {
        Arena a; arena_init(&a, 4096); Json *v = peerd_json(&cred, "GET", "/v1/status", NULL, 0, 1500, &a);
        if (v) { pr->reachable = true; pr->latency_ms = now_ms() - t0; snprintf(pr->target, sizeof(pr->target), "%s", cred.url); snprintf(pr->transport, sizeof(pr->transport), "peerd-tls"); parse_probe_json(v, pr); arena_free(&a); return; }
        arena_free(&a);
    }
    const char *targets[2]; size_t nt = ssh_targets(cfg, name, peer, targets);
    if (!nt) { snprintf(pr->err, sizeof(pr->err), "no SSH target"); return; }
    static const char *k_probe_py = "python3 -c 'import json,os,platform,subprocess,urllib.request\nos.environ[\"PATH\"]=\"/opt/homebrew/bin:/usr/local/bin:\"+os.environ.get(\"PATH\",\"\")\nver=\"\"\nfor b in [os.path.expanduser(\"~/.local/bin/bscode\"),\"bscode\"]:\n try:\n  r=subprocess.run([b,\"--version\"],capture_output=True,text=True,timeout=3)\n  if r.returncode==0 and r.stdout.strip(): ver=r.stdout.strip();break\n except Exception: pass\nsrvs=[]\nfor p in [8080,11434,1234,8000]:\n try:\n  with urllib.request.urlopen(f\"http://127.0.0.1:{p}/v1/models\",timeout=0.4) as r:\n   ms=[m[\"id\"] for m in json.loads(r.read().decode(\"utf-8\",\"ignore\")).get(\"data\",[]) if isinstance(m,dict) and m.get(\"id\")];\n   if ms: srvs.append({\"port\":p,\"models\":ms})\n except Exception: pass\nprint(json.dumps({\"os\":platform.system().lower(),\"arch\":platform.machine(),\"version\":ver,\"home\":os.path.expanduser(\"~\"),\"servers\":srvs}))'";
    Buf out, err_b; buf_init(&out); buf_init(&err_b); t0 = now_ms(); char matched[128] = {0};
    if (!run_ssh(targets, nt, k_probe_py, NULL, 0, 8000, matched, &out, &err_b)) {
        Arena a; arena_init(&a, 4096); char err[64]; Json *v = json_parse(&a, out.data, out.len, err, sizeof(err));
        pr->reachable = true; pr->latency_ms = now_ms() - t0; snprintf(pr->target, sizeof(pr->target), "%s", matched);
        snprintf(pr->transport, sizeof(pr->transport), "ssh"); parse_probe_json(v, pr); arena_free(&a);
    } else {
        snprintf(pr->target, sizeof(pr->target), "%s", targets[0]); snprintf(pr->transport, sizeof(pr->transport), "ssh");
        if (err_b.len) { trim_ascii(err_b.data); snprintf(pr->err, sizeof(pr->err), "%s", err_b.data); } else snprintf(pr->err, sizeof(pr->err), "unreachable");
    }
    buf_free(&out); buf_free(&err_b);
}
void peers_status_summary(const BsConfig *cfg, Buf *out) {
    if (!cfg || !out) return;
    for (size_t i = 0; i < cfg->n_peers; i++) {
        PeerProbe pr; probe_peer(cfg, cfg->peers[i].name, &cfg->peers[i], &pr);
        if (pr.reachable) buf_printf(out, "ok   peer %s: %s [%s] (%llums)\n", cfg->peers[i].name, pr.target, pr.transport, (unsigned long long)pr.latency_ms);
        else buf_printf(out, "NO   peer %s: %s\n", cfg->peers[i].name, pr.err);
        free_probe(&pr);
    }
}

/* ---------- Daemon Install & Pairing ---------- */

static int install_daemon_service(uint16_t port, Buf *msg) {
    char exe[PATH_MAX] = BS_COMMAND;
#if defined(__APPLE__)
    uint32_t sz = sizeof(exe); if (_NSGetExecutablePath(exe, &sz) != 0) snprintf(exe, sizeof(exe), BS_COMMAND);
#else
    ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1); if (rl > 0) exe[rl] = '\0';
#endif
    BsPaths bp; bs_paths_get(&bp); Buf body, path, out, err_b; buf_init(&body); buf_init(&path); buf_init(&out); buf_init(&err_b); int rc = -1;
#if defined(__APPLE__)
    buf_printf(&path, "%s/Library/LaunchAgents", bp.home); (void)ensure_dir_p(path.data, 0755); buf_puts(&path, "/com.bscode.peerd.plist"); (void)ensure_dir_p(bp.logs_dir, 0755);
    buf_printf(&body, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict><key>Label</key><string>com.bscode.peerd</string><key>ProgramArguments</key><array><string>%s</string><string>peerd</string><string>--bind</string><string>0.0.0.0:%u</string></array><key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>StandardOutPath</key><string>%s/peerd.log</string><key>StandardErrorPath</key><string>%s/peerd.log</string></dict></plist>\n", exe, (unsigned)port, bp.logs_dir, bp.logs_dir);
    if (!write_atomic(path.data, body.data, body.len, 0644)) {
        char *a1[] = {"launchctl", "unload", "-w", path.data, NULL}, *a2[] = {"launchctl", "load", "-w", path.data, NULL};
        (void)run_proc_io(a1, NULL, 0, 5000, &out, &err_b); rc = run_proc_io(a2, NULL, 0, 5000, &out, &err_b);
        if (!rc) buf_printf(msg, "installed and started launchd agent %s", path.data);
    }
#else
    buf_printf(&path, "%s/.config/systemd/user", bp.home); (void)ensure_dir_p(path.data, 0755); buf_puts(&path, "/bscode-peerd.service");
    buf_printf(&body, "[Unit]\nDescription=%s peer mesh daemon\nAfter=network-online.target\n\n[Service]\nExecStart=%s peerd --bind 0.0.0.0:%u\nRestart=always\nRestartSec=2\n\n[Install]\nWantedBy=default.target\n", BS_COMMAND, exe, (unsigned)port);
    if (!write_atomic(path.data, body.data, body.len, 0644)) {
        char *a1[] = {"systemctl", "--user", "daemon-reload", NULL}, *a2[] = {"systemctl", "--user", "enable", "--now", "bscode-peerd.service", NULL};
        (void)run_proc_io(a1, NULL, 0, 5000, &out, &err_b); rc = run_proc_io(a2, NULL, 0, 5000, &out, &err_b);
        if (!rc) buf_printf(msg, "installed and started systemd user unit %s", path.data);
    }
#endif
    if (rc) buf_puts(msg, err_b.len ? err_b.data : "daemon install failed");
    buf_free(&body); buf_free(&path); buf_free(&out); buf_free(&err_b); return rc;
}

static int pair_peerd(const char *peer_name, uint16_t port, Buf *msg) {
    BsConfig cfg; config_init_defaults(&cfg); (void)config_load(&cfg, NULL, false);
    const PeerConfig *pc = config_find_peer(&cfg, peer_name); if (!pc) { config_free(&cfg); buf_printf(msg, "no peer %s", peer_name); return -1; }
    const char *targets[2]; size_t nt = ssh_targets(&cfg, peer_name, pc, targets);
    Buf cmd, out, err_b; buf_init(&cmd); buf_init(&out); buf_init(&err_b); char matched[128] = {0}, err[64];
    buf_printf(&cmd, "export PATH=/opt/homebrew/bin:/usr/local/bin:$HOME/.local/bin:$PATH; ~/.local/bin/bscode peerd-cred --port %u", (unsigned)port);
    int rc = -1; Arena a; arena_init(&a, 4096);
    if (run_ssh(targets, nt, cmd.data, NULL, 0, 8000, matched, &out, &err_b)) { buf_printf(msg, "ssh failed: %s", err_b.len ? err_b.data : "unreachable"); goto done; }
    Json *v = json_parse(&a, out.data, out.len, err, sizeof(err));
    const char *tok = v ? json_str(v, "token", "") : "", *fp = v ? json_str(v, "fingerprint", "") : "";
    if (!*tok || !*fp) { buf_puts(msg, "bad peerd-cred output"); goto done; }
    char host_ip[128]; snprintf(host_ip, sizeof(host_ip), "%s", matched);
    buf_clear(&out); buf_clear(&err_b); char *gargv[] = {"ssh", "-G", matched, NULL};
    if (!run_proc_io(gargv, NULL, 0, 3000, &out, &err_b) && out.len) for (char *ln = out.data, *nl; ln && *ln; ln = nl ? nl + 1 : NULL) {
        nl = strchr(ln, '\n'); if (nl) *nl = '\0';
        if (!strncmp(ln, "hostname ", 9)) { char *ip = ln + 9; trim_ascii(ip); if (*ip) snprintf(host_ip, sizeof(host_ip), "%s", ip); break; }
    }
    PeerCred cred = {0}; snprintf(cred.token, sizeof(cred.token), "%s", tok); snprintf(cred.fp, sizeof(cred.fp), "%s", fp);
    snprintf(cred.url, sizeof(cred.url), "https://%s:%u", host_ip, (unsigned)port);
    BsPaths bp; bs_paths_get(&bp); Json *store = read_json_obj(&a, bp.peer_tokens_file, 1024 * 1024); if (!store) store = json_new_obj(&a);
    Json *peers = json_get(store, "peers"); if (!peers || peers->kind != J_OBJ) { peers = json_new_obj(&a); json_obj_set(&a, store, "peers", peers); }
    Json *ent = json_new_obj(&a); json_obj_set(&a, ent, "token", json_new_str(&a, cred.token)); json_obj_set(&a, ent, "fingerprint", json_new_str(&a, cred.fp)); json_obj_set(&a, ent, "url", json_new_str(&a, cred.url));
    json_obj_set(&a, peers, peer_name, ent); buf_clear(&out); json_write(&out, store); buf_push_c(&out, '\n'); (void)write_atomic(bp.peer_tokens_file, out.data, out.len, 0600);
    for (size_t i = 0; i < cfg.n_peers; i++) if (!strcmp(cfg.peers[i].name, peer_name)) { free(cfg.peers[i].peerd_url); free(cfg.peers[i].peerd_fingerprint); cfg.peers[i].peerd_url = bs_strdup(cred.url); cfg.peers[i].peerd_fingerprint = bs_strdup(cred.fp); }
    (void)config_save_user(&cfg);
    if (peerd_ok(&cred, "GET", "/v1/status", NULL, 0, 1500)) { buf_printf(msg, "paired peerd %s: %s (%.16s...)", peer_name, cred.url, cred.fp); rc = 0; }
    else buf_printf(msg, "paired credentials from SSH but direct TLS %s failed; SSH fallback stays active", cred.url);
done:
    arena_free(&a); buf_free(&cmd); buf_free(&out); buf_free(&err_b); config_free(&cfg); return rc;
}

/* ---------- Session Sync (<= 2 MB Push Chunks + Binary Pull) ---------- */

static int parse_sess_ver(const char *fn) {
    if (!strcmp(fn, "session.jsonl") || !strcmp(fn, "session.jsonl.zstd")) return 0;
    if (!strncmp(fn, "session.v", 9)) { char *e = NULL; long v = strtol(fn + 9, &e, 10); if (e != fn + 9 && (!strcmp(e, ".jsonl") || !strcmp(e, ".jsonl.zstd"))) return (int)v; }
    return -1;
}
static int cmp_sync_desc(const void *a, const void *b) { const SyncItem *x = a, *y = b; return (y->mtime_ms > x->mtime_ms) ? 1 : (y->mtime_ms < x->mtime_ms) ? -1 : 0; }
static void set_baseline(Arena *a, Json *obj, const char *id, uint64_t lm, uint64_t ls, uint64_t rm, uint64_t rs) {
    Json *b = json_new_obj(a);
    json_obj_set(a, b, "localMtimeMs", json_new_num(a, (double)lm)); json_obj_set(a, b, "localSize", json_new_num(a, (double)ls));
    json_obj_set(a, b, "remoteMtimeMs", json_new_num(a, (double)rm)); json_obj_set(a, b, "remoteSize", json_new_num(a, (double)rs));
    json_obj_set(a, obj, id, b);
}

static size_t scan_local_sessions(bool inc_tmp, uint64_t since_ms, size_t limit, const char *cwd_f, SyncItem **out_items) {
    char root[PATH_MAX], tproj[260] = {0}; sessions_root(root, sizeof(root));
    if (cwd_f && *cwd_f) session_project_key(cwd_f, tproj, sizeof(tproj));
    SyncItem *arr = NULL; size_t n = 0, cap = 0; Buf pb; buf_init(&pb); DIR *rp = opendir(root), *sp, *fp; struct dirent *pe, *se, *fe;
    while (rp && (pe = readdir(rp))) {
        const char *proj = pe->d_name;
        if (proj[0] == '.' || (*tproj && strcmp(proj, tproj)) || (!inc_tmp && is_temp_project_key(proj))) continue;
        buf_clear(&pb); buf_printf(&pb, "%s/%s", root, proj); if (!(sp = opendir(pb.data))) continue;
        while ((se = readdir(sp))) {
            const char *sid = se->d_name; if (sid[0] == '.' || strlen(sid) >= 80) continue;
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s", root, proj, sid); if (!(fp = opendir(pb.data))) continue;
            int bv = -1; char *bfn = NULL;
            while ((fe = readdir(fp))) { int v = parse_sess_ver(fe->d_name); if (v > bv && strlen(fe->d_name) < 64) { bv = v; free(bfn); bfn = bs_strdup(fe->d_name); } }
            closedir(fp); if (bv < 0 || !bfn) { free(bfn); continue; }
            buf_clear(&pb); buf_printf(&pb, "%s/%s/%s/%s", root, proj, sid, bfn); struct stat st; uint64_t ms = 0;
            if (!stat(pb.data, &st) && (!since_ms || (ms = stat_mtime_ms(&st)) >= since_ms)) {
                ms = stat_mtime_ms(&st); Arena a; arena_init(&a, 4096); Json *hdr = NULL;
                if (!session_read_header(pb.data, &a, &hdr) && hdr) {
                    const Json *ps = json_get(hdr, "parentSession"); const char *cwd = json_str(hdr, "cwd", "");
                    bool sub = !strcmp(json_str(hdr, "origin", ""), "subagent") || (ps && ps->kind != J_NULL);
                    if (!sub && (!cwd_f || !*cwd_f || (*cwd && !strcmp(cwd, cwd_f)))) {
                        if (n == cap) { cap = cap ? cap * 2 : 32; arr = realloc(arr, cap * sizeof(*arr)); }
                        SyncItem *it = &arr[n++]; memset(it, 0, sizeof(*it)); it->mtime_ms = ms; it->size = (uint64_t)st.st_size;
                        snprintf(it->id, sizeof(it->id), "%.*s", 79, sid); snprintf(it->proj, sizeof(it->proj), "%.*s", 259, proj);
                        snprintf(it->fname, sizeof(it->fname), "%.*s", 63, bfn); snprintf(it->cwd, sizeof(it->cwd), "%.*s", PATH_MAX - 1, cwd);
                        snprintf(it->rel, sizeof(it->rel), "%s/%s/%s", it->proj, it->id, it->fname);
                    }
                }
                arena_free(&a);
            }
            free(bfn);
        }
        closedir(sp);
    }
    if (rp) closedir(rp);
    buf_free(&pb); if (n > 1) qsort(arr, n, sizeof(*arr), cmp_sync_desc);
    if (limit && n > limit) n = limit;
    *out_items = arr; return n;
}

static int flush_push_batch(bool use_peerd, const PeerCred *cred, const char *const *targets, size_t nt, Buf *ej, const Json *lt,
                            bool send_t, Arena *a, Json *prev_st, const SyncItem **bi, const uint64_t *brs, size_t bc, size_t *pushed) {
    Buf body; buf_init(&body); buf_printf(&body, "{\"entries\":[%s],\"titles\":", ej->data);
    if (send_t && lt) json_write(&body, lt); else buf_puts(&body, "{}");
    buf_push_c(&body, '}');
    int rc = -1;
    if (use_peerd) rc = peerd_ok(cred, "POST", "/v1/sessions/push", body.data, body.len, 30000) ? 0 : -1;
    else {
        static const char *k_push_py = "python3 -c 'import base64,json,os,sys\nreq=json.loads(sys.stdin.read());root=os.path.expanduser(\"~/.dsh/sessions\")\nfor e in req.get(\"entries\",[]):\n f=os.path.join(root,e[\"fileRel\"]);os.makedirs(os.path.dirname(f),0o700,True);t=f\"{f}.{os.getpid()}.tmp\"\n open(t,\"wb\").write(base64.b64decode(e[\"dataB64\"]));os.chmod(t,0o600);os.replace(t,f)\n if e.get(\"mtimeMs\"): os.utime(f,(e[\"mtimeMs\"]/1000.0,e[\"mtimeMs\"]/1000.0))\nts=req.get(\"titles\") or {}\nif ts:\n tp=os.path.expanduser(\"~/.bs/session-titles.json\");os.makedirs(os.path.dirname(tp),exist_ok=True);cur=json.load(open(tp)) if os.path.exists(tp) else {};ch=False\n for k,v in ts.items():\n  if v and not cur.get(k): cur[k]=v;ch=True\n if ch: json.dump(cur,open(tp,\"w\"),indent=2)'";
        Buf o, e; buf_init(&o); buf_init(&e); rc = run_ssh(targets, nt, k_push_py, body.data, body.len, 25000, NULL, &o, &e); buf_free(&o); buf_free(&e);
    }
    buf_free(&body);
    if (!rc) for (size_t i = 0; i < bc; i++) { set_baseline(a, prev_st, bi[i]->id, bi[i]->mtime_ms, bi[i]->size, bi[i]->mtime_ms, brs[i]); (*pushed)++; }
    return rc;
}

static int sync_one_peer(const BsConfig *cfg, const char *pname, const PeerConfig *peer, const char *dir,
                         const char *cwd_only, bool all_p, uint64_t since_d, bool inc_tmp, bool dry, bool as_json, Buf *out) {
    uint64_t t0 = now_ms(), sm = all_p ? 0 : (since_d ? since_d : 30) * 86400000ULL, since_ms = (sm && t0 > sm) ? (t0 - sm) : 0;
    size_t limit = all_p ? 0 : 250; BsPaths bp; bs_paths_get(&bp); Arena a; arena_init(&a, 16384); char err[64];
    Json *rcfg = cfg->raw_user_json ? json_parse(&a, cfg->raw_user_json, strlen(cfg->raw_user_json), err, sizeof(err)) : NULL;
    Json *pm = (rcfg && json_get(rcfg, "peers") && json_get(json_get(rcfg, "peers"), pname)) ? json_get(json_get(json_get(rcfg, "peers"), pname), "pathMap") : NULL;
    PeerCred cred; bool use_peerd = resolve_peerd_cred(pname, peer, &cred);
    const char *r_home_hint = (peer && peer->remote_home && *peer->remote_home) ? peer->remote_home : NULL;
    if (cwd_only && *cwd_only && !r_home_hint && use_peerd) {
        Json *st_j = peerd_json(&cred, "GET", "/v1/status", NULL, 0, 1500, &a);
        if (st_j) { const char *sh = json_str(st_j, "home", ""); if (*sh) r_home_hint = sh; }
        else use_peerd = false;
    }
    char rem_cwd[PATH_MAX] = {0}, rem_proj[260] = {0};
    if (cwd_only && *cwd_only) { map_peer_path(cwd_only, bp.home, r_home_hint, pm, true, rem_cwd, sizeof(rem_cwd)); session_project_key(rem_cwd, rem_proj, sizeof(rem_proj)); }
    Buf inv_req, sout, serr; buf_init(&inv_req); buf_init(&sout); buf_init(&serr);
    buf_printf(&inv_req, "{\"sinceMs\":%llu,\"limit\":%zu,\"includeTmp\":%s,\"sessionId\":\"\",\"remoteCwd\":", (unsigned long long)since_ms, limit, inc_tmp ? "true" : "false");
    buf_jstr(&inv_req, rem_cwd); buf_puts(&inv_req, ",\"remoteProj\":"); buf_jstr(&inv_req, rem_proj); buf_push_c(&inv_req, '}');
    Json *inv_json = use_peerd ? peerd_json(&cred, "POST", "/v1/sessions/inventory", inv_req.data, inv_req.len, 5000, &a) : NULL;
    use_peerd = (inv_json != NULL);
    const char *targets[2]; size_t nt = ssh_targets(cfg, pname, peer, targets);
    if (!use_peerd) {
        static const char *k_inv_py = "python3 -c 'import json,os,re,subprocess,sys\nreq=json.loads(sys.stdin.read() or \"{}\");root=os.path.expanduser(\"~/.dsh/sessions\")\nsm,lim,it,tc,tpj=req.get(\"sinceMs\") or 0,req.get(\"limit\") or 250,bool(req.get(\"includeTmp\")),req.get(\"remoteCwd\") or \"\",req.get(\"remoteProj\") or \"\"\ntr,lr,cs=re.compile(r\"^--(private-)?(var-folders|tmp)-\",re.I),re.compile(r\"^session(?:\\.v(\\d+))?\\.jsonl(?:\\.zstd)?$\"),[]\nif os.path.isdir(root):\n for p in os.listdir(root):\n  if p[0]==\".\" or (tpj and p!=tpj) or (not it and tr.match(p)): continue\n  pd=os.path.join(root,p)\n  if not os.path.isdir(pd): continue\n  for s in os.listdir(pd):\n   if s[0]==\".\": continue\n   sd=os.path.join(pd,s)\n   if not os.path.isdir(sd): continue\n   b=None\n   for f in os.listdir(sd):\n    m=lr.match(f)\n    if m and (b is None or int(m.group(1) or 0)>b[0]): b=(int(m.group(1) or 0),f)\n   if not b: continue\n   fp=os.path.join(sd,b[1]);st=os.stat(fp);ms=st.st_mtime*1000\n   if sm and ms<sm: continue\n   cs.append((ms,st.st_size,p,s,b[1],fp))\ncs.sort(key=lambda x:x[0],reverse=True);oi=[]\nfor ms,sz,p,s,fn,fp in cs:\n try:\n  hd=open(fp,\"rb\").read(65536);ln=(subprocess.run([\"zstd\",\"-dc\",\"--\",fp],capture_output=True,timeout=3).stdout if hd[:4]==b\"\\x28\\xb5\\x2f\\xfd\" else hd).split(b\"\\n\",1)[0];h=json.loads(ln.decode(\"utf-8\",\"replace\"))\n except Exception: continue\n if not h.get(\"id\") or h.get(\"origin\")==\"subagent\" or h.get(\"parentSession\"): continue\n cw=h.get(\"cwd\") or \"\"\n if tc and (not cw or os.path.normpath(cw)!=os.path.normpath(tc)): continue\n oi.append({\"id\":h[\"id\"],\"proj\":p,\"fileName\":fn,\"fileRel\":f\"{p}/{s}/{fn}\",\"cwd\":cw,\"mtimeMs\":ms,\"size\":sz})\n if lim and len(oi)>=lim: break\ntpf=os.path.expanduser(\"~/.bs/session-titles.json\");print(json.dumps({\"home\":os.path.expanduser(\"~\"),\"items\":oi,\"titles\":json.load(open(tpf)) if os.path.exists(tpf) else {}}))'";
        if (!run_ssh(targets, nt, k_inv_py, inv_req.data, inv_req.len, 20000, NULL, &sout, &serr)) inv_json = json_parse(&a, sout.data, sout.len, err, sizeof(err));
    }
    buf_free(&inv_req);
    if (!inv_json || inv_json->kind != J_OBJ) { buf_printf(out, "sync %s failed: %s\n", pname, serr.len ? serr.data : "unreachable"); buf_free(&sout); buf_free(&serr); arena_free(&a); return -1; }
    const char *r_home = json_str(inv_json, "home", ""); if (!*r_home && peer->remote_home) r_home = peer->remote_home;
    Json *ritems_j = json_get(inv_json, "items"); size_t nr_raw = (ritems_j && ritems_j->kind == J_ARR) ? ritems_j->u.arr.len : 0, nr = 0;
    SyncItem *rem = calloc(nr_raw ? nr_raw : 1, sizeof(SyncItem));
    for (size_t i = 0; i < nr_raw; i++) {
        Json *it = ritems_j->u.arr.items[i]; const char *id = json_str(it, "id", ""), *pj = json_str(it, "proj", ""), *fn = json_str(it, "fileName", ""), *cw = json_str(it, "cwd", "");
        if (!is_safe_seg(pj) || !is_safe_seg(id) || !is_safe_seg(fn)) continue;
        if (cwd_only && *cwd_only) { char mc[PATH_MAX]; map_peer_path(cw, r_home, bp.home, pm, false, mc, sizeof(mc)); if (!*cw || strcmp(mc, cwd_only)) continue; }
        SyncItem *r = &rem[nr++]; snprintf(r->id, sizeof(r->id), "%s", id); snprintf(r->proj, sizeof(r->proj), "%s", pj); snprintf(r->fname, sizeof(r->fname), "%s", fn);
        snprintf(r->rel, sizeof(r->rel), "%s/%s/%s", pj, id, fn); snprintf(r->cwd, sizeof(r->cwd), "%s", cw); r->mtime_ms = (uint64_t)json_i64(it, "mtimeMs", 0); r->size = (uint64_t)json_i64(it, "size", 0);
    }
    SyncItem *loc = NULL; size_t nl = scan_local_sessions(inc_tmp, since_ms, limit, cwd_only, &loc);
    Buf sstate_p; buf_init(&sstate_p); buf_printf(&sstate_p, "%s/peer-sync-state.json", bp.bs_home);
    Json *all_st = read_json_obj(&a, sstate_p.data, 8 * 1024 * 1024); if (!all_st) all_st = json_new_obj(&a);
    Json *prev_st = json_get(all_st, pname); if (!prev_st || prev_st->kind != J_OBJ) { prev_st = json_new_obj(&a); json_obj_set(&a, all_st, pname, prev_st); }
    size_t *pull_idx = calloc(nr ? nr : 1, sizeof(size_t)), *push_idx = calloc(nl ? nl : 1, sizeof(size_t)), npull = 0, npush = 0, skipped = 0, conflicts = 0;
    for (size_t i = 0; i < nl; i++) {
        const SyncItem *l = &loc[i], *r = NULL; for (size_t j = 0; j < nr; j++) if (!strcmp(rem[j].id, l->id)) { r = &rem[j]; break; }
        if (!r) { if (!strcmp(dir, "pull")) skipped++; else push_idx[npush++] = i; continue; }
        Json *p = json_get(prev_st, l->id);
        bool lc = !p || u64_diff(l->mtime_ms, (uint64_t)json_i64(p, "localMtimeMs", 0)) > 1000 || l->size != (uint64_t)json_i64(p, "localSize", 0);
        bool rc = !p || u64_diff(r->mtime_ms, (uint64_t)json_i64(p, "remoteMtimeMs", 0)) > 1000 || r->size != (uint64_t)json_i64(p, "remoteSize", 0);
        if ((!lc && !rc) || (!p && lc && rc && u64_diff(r->mtime_ms, l->mtime_ms) <= 2000)) { skipped++; continue; }
        bool want_pull = (!lc && rc) || (lc && rc && (conflicts++, r->mtime_ms > l->mtime_ms));
        if (want_pull) { if (!strcmp(dir, "push")) skipped++; else pull_idx[npull++] = (size_t)(r - rem); }
        else { if (!strcmp(dir, "pull")) skipped++; else push_idx[npush++] = i; }
    }
    for (size_t j = 0; j < nr; j++) { bool seen = false; for (size_t i = 0; i < nl; i++) if (!strcmp(loc[i].id, rem[j].id)) seen = true; if (!seen) { if (!strcmp(dir, "push")) skipped++; else pull_idx[npull++] = j; } }
    size_t pulled = 0, pushed = 0, titles_merged = 0; char root[PATH_MAX]; sessions_root(root, sizeof(root));
    if (!dry && npull > 0) {
        Buf req_b, bin, dd, df; buf_init(&req_b); buf_init(&bin); buf_init(&dd); buf_init(&df); buf_puts(&req_b, use_peerd ? "{\"files\":[" : "[");
        for (size_t k = 0; k < npull; k++) { if (k) buf_push_c(&req_b, ','); buf_jstr(&req_b, rem[pull_idx[k]].rel); }
        buf_puts(&req_b, use_peerd ? "]}" : "]"); bool ok = false;
        if (use_peerd) { HttpResponse hr; if (!peerd_http(&cred, "POST", "/v1/sessions/pull", req_b.data, req_b.len, 30000, &hr) && hr.status >= 200 && hr.status < 300) { buf_push(&bin, hr.body.data, hr.body.len); ok = true; } http_response_free(&hr); }
        else { buf_clear(&serr); ok = !run_ssh(targets, nt, "python3 -c 'import json,os,struct,sys\nroot=os.path.expanduser(\"~/.dsh/sessions\")\nfor rel in json.loads(sys.stdin.read() or \"[]\"):\n fp=os.path.join(root,rel)\n if os.path.isfile(fp):\n  d=open(fp,\"rb\").read();ms=int(os.stat(fp).st_mtime*1000);rb=rel.encode();sys.stdout.buffer.write(struct.pack(\"<I\",len(rb))+rb+struct.pack(\"<QQ\",len(d),ms)+d)\nsys.stdout.buffer.flush()'", req_b.data, req_b.len, 25000, NULL, &bin, &serr); }
        buf_free(&req_b);
        for (size_t pos = 0; ok && bin.len - pos >= 20;) {
            uint32_t rlen = get_le32((unsigned char *)bin.data + pos); pos += 4;
            if ((size_t)rlen > bin.len - pos || 16 > bin.len - pos - (size_t)rlen) break;
            char rel[PATH_MAX]; size_t cl = rlen < sizeof(rel) - 1 ? rlen : sizeof(rel) - 1; memcpy(rel, bin.data + pos, cl); rel[cl] = '\0'; pos += rlen;
            uint64_t dlen = get_le64((unsigned char *)bin.data + pos), ms = get_le64((unsigned char *)bin.data + pos + 8); pos += 16;
            if (dlen > (uint64_t)(bin.len - pos)) break;
            const SyncItem *r = NULL; for (size_t k = 0; k < npull; k++) if (!strcmp(rem[pull_idx[k]].rel, rel)) { r = &rem[pull_idx[k]]; break; }
            if (r) {
                char mc[PATH_MAX], dp[260]; map_peer_path(r->cwd, r_home, bp.home, pm, false, mc, sizeof(mc));
                if (*mc) session_project_key(mc, dp, sizeof(dp)); else snprintf(dp, sizeof(dp), "%s", r->proj);
                buf_clear(&dd); buf_printf(&dd, "%s/%s/%s", root, dp, r->id); buf_clear(&df); buf_printf(&df, "%s/%s", dd.data, r->fname);
                if (!ensure_dir_p(dd.data, 0700) && !write_atomic(df.data, bin.data + pos, (size_t)dlen, 0600)) {
                    if (*mc) (void)session_reanchor_cwd(df.data, mc, NULL);
                    uint64_t ems = ms > r->mtime_ms ? ms : r->mtime_ms; if (ems) (void)set_file_mtime_ms(df.data, ems);
                    struct stat st; if (!stat(df.data, &st)) { set_baseline(&a, prev_st, r->id, stat_mtime_ms(&st), (uint64_t)st.st_size, r->mtime_ms, r->size); pulled++; }
                }
            }
            pos += (size_t)dlen;
        }
        buf_free(&dd); buf_free(&df); buf_free(&bin);
    }
    Json *local_titles = read_json_obj(&a, bp.session_titles, 4 * 1024 * 1024);
    if (!dry && npush > 0) {
        Buf batch, ent_b, raw, rew, b64, sf, hdr_l; buf_init(&batch); buf_init(&ent_b); buf_init(&raw); buf_init(&rew); buf_init(&b64); buf_init(&sf); buf_init(&hdr_l);
        size_t b_cnt = 0; bool sent_titles = false; const SyncItem *b_items[128]; uint64_t b_rsz[128];
        for (size_t k = 0; k < npush; k++) {
            const SyncItem *l = &loc[push_idx[k]]; char rcwd[PATH_MAX], rproj[260]; buf_clear(&sf); buf_printf(&sf, "%s/%s", root, l->rel);
            map_peer_path(l->cwd, bp.home, r_home, pm, true, rcwd, sizeof(rcwd));
            if (*rcwd) session_project_key(rcwd, rproj, sizeof(rproj)); else snprintf(rproj, sizeof(rproj), "%s", l->proj);
            buf_clear(&rew); buf_clear(&raw); buf_clear(&b64); const Buf *pay = &raw;
            if (*rcwd) { Arena ha; arena_init(&ha, 4096); Json *hdr = NULL; if (!session_read_header(sf.data, &ha, &hdr) && hdr) { json_obj_set(&ha, hdr, "cwd", json_new_str(&ha, rcwd)); buf_clear(&hdr_l); json_write(&hdr_l, hdr); if (!zstd_rewrite_frame0(sf.data, hdr_l.data, hdr_l.len, &rew) && rew.len) pay = &rew; } arena_free(&ha); }
            if (pay == &raw && read_file_buf(sf.data, 64 * 1024 * 1024, &raw)) continue;
            b64_encode((const unsigned char *)pay->data, pay->len, &b64);
            buf_clear(&ent_b); buf_puts(&ent_b, "{\"fileRel\":"); buf_clear(&hdr_l); buf_printf(&hdr_l, "%s/%s/%s", rproj, l->id, l->fname); buf_jstr(&ent_b, hdr_l.data);
            buf_puts(&ent_b, ",\"cwd\":"); buf_jstr(&ent_b, rcwd); buf_printf(&ent_b, ",\"mtimeMs\":%llu,\"dataB64\":", (unsigned long long)l->mtime_ms); buf_jstr(&ent_b, b64.data); buf_push_c(&ent_b, '}');
            if (b_cnt > 0 && (batch.len + ent_b.len > PUSH_BATCH_MAX || b_cnt >= 128)) { if (!flush_push_batch(use_peerd, &cred, targets, nt, &batch, local_titles, !sent_titles, &a, prev_st, b_items, b_rsz, b_cnt, &pushed)) sent_titles = true; buf_clear(&batch); b_cnt = 0; }
            if (batch.len) buf_push_c(&batch, ',');
            buf_push(&batch, ent_b.data, ent_b.len); b_items[b_cnt] = l; b_rsz[b_cnt++] = pay->len;
        }
        if (b_cnt > 0) (void)flush_push_batch(use_peerd, &cred, targets, nt, &batch, local_titles, !sent_titles, &a, prev_st, b_items, b_rsz, b_cnt, &pushed);
        buf_free(&batch); buf_free(&ent_b); buf_free(&raw); buf_free(&rew); buf_free(&b64); buf_free(&sf); buf_free(&hdr_l);
    }
    if (!dry) {
        Json *rt = json_get(inv_json, "titles");
        if (rt && rt->kind == J_OBJ) for (size_t i = 0; i < rt->u.obj.len; i++) { const char *sid = rt->u.obj.items[i].key; Json *tv = rt->u.obj.items[i].val; if (sid && tv && tv->kind == J_STR && tv->u.str.len && !(local_titles && json_get(local_titles, sid)) && !session_rename(sid, tv->u.str.s)) titles_merged++; }
        Buf sb; buf_init(&sb); json_write(&sb, all_st); buf_push_c(&sb, '\n'); (void)write_atomic(sstate_p.data, sb.data, sb.len, 0600); buf_free(&sb);
        BsConfig ucfg; config_init_defaults(&ucfg);
        if (!config_load(&ucfg, NULL, false)) { for (size_t i = 0; i < ucfg.n_peers; i++) if (!strcmp(ucfg.peers[i].name, pname)) { if (*r_home) { free(ucfg.peers[i].remote_home); ucfg.peers[i].remote_home = bs_strdup(r_home); } ucfg.peers[i].last_sync_at = t0; } (void)config_save_user(&ucfg); }
        config_free(&ucfg);
    }
    if (as_json) { buf_puts(out, "{\"peer\":"); buf_jstr(out, pname); buf_printf(out, ",\"pulled\":%zu,\"pushed\":%zu,\"skipped\":%zu,\"conflicts\":%zu,\"titlesMerged\":%zu,\"dryRun\":%s,\"transport\":", dry ? npull : pulled, dry ? npush : pushed, skipped, conflicts, titles_merged, dry ? "true" : "false"); buf_jstr(out, use_peerd ? "peerd-tls" : "ssh"); buf_printf(out, ",\"elapsedMs\":%llu}", (unsigned long long)(now_ms() - t0)); }
    else buf_printf(out, "%ssync %s: pulled %zu, pushed %zu, skipped %zu [%s · %llums]\n", dry ? "[dry-run] " : "", pname, dry ? npull : pulled, dry ? npush : pushed, skipped, use_peerd ? "peerd-tls" : "ssh", (unsigned long long)(now_ms() - t0));
    buf_free(&sstate_p); free(rem); free(loc); free(pull_idx); free(push_idx); buf_free(&sout); buf_free(&serr); arena_free(&a); return 0;
}

int peers_sync(const BsConfig *cfg_in, const char *peer_name, bool pull, bool push, const char *cwd_only,
               bool all_projects, uint64_t since_days, bool include_tmp, bool dry_run, bool as_json, Buf *out) {
    BsConfig loaded; config_init_defaults(&loaded); (void)config_load(&loaded, NULL, false);
    const BsConfig *cfg = (cfg_in && cfg_in->n_peers > 0) ? cfg_in : &loaded;
    const char *dir = (pull && !push) ? "pull" : (push && !pull) ? "push" : "both";
    Buf lout; buf_init(&lout); Buf *dst = out ? out : &lout; if (as_json) buf_push_c(dst, '[');
    int rc = 0, cnt = 0;
    for (size_t i = 0; i < cfg->n_peers; i++) {
        if (peer_name && *peer_name && strcmp(cfg->peers[i].name, peer_name)) continue;
        if (as_json && cnt > 0) buf_push_c(dst, ',');
        cnt++; if (sync_one_peer(cfg, cfg->peers[i].name, &cfg->peers[i], dir, cwd_only, all_projects, since_days, include_tmp, dry_run, as_json, dst)) rc = -1;
    }
    if (as_json) buf_puts(dst, "]\n");
    if (!cnt) { buf_puts(dst, peer_name && *peer_name ? "peer not found\n" : "no peers configured\n"); rc = -1; }
    if (!out && dst->len) fputs(dst->data, stdout);
    buf_free(&lout); config_free(&loaded); return rc;
}
static ProviderConfig *add_prov_slot(BsConfig *cfg, const char *name, const char *url, size_t nm) {
    cfg->providers = realloc(cfg->providers, (cfg->n_providers + 1) * sizeof(ProviderConfig));
    ProviderConfig *np = &cfg->providers[cfg->n_providers++]; memset(np, 0, sizeof(*np));
    np->name = bs_strdup(name); np->base_url = bs_strdup(url); np->models = calloc(nm ? nm : 1, sizeof(char *)); return np;
}
static int import_from_peer(BsConfig *cfg, const char *pname, bool want_local, bool want_api, bool with_keys, bool force, Buf *out) {
    const PeerConfig *pc = config_find_peer(cfg, pname); if (!pc) { buf_printf(out, "no peer %s", pname); return -1; }
    PeerProbe pr; probe_peer(cfg, pname, pc, &pr); if (!pr.reachable) { buf_printf(out, "peer %s unreachable: %s", pname, pr.err); free_probe(&pr); return -1; }
    Arena a; arena_init(&a, 8192); char err[64]; PeerCred cred; const char *req_b = with_keys ? "{\"withKeys\":true}" : "{\"withKeys\":false}";
    Json *exp = resolve_peerd_cred(pname, pc, &cred) ? peerd_json(&cred, "POST", "/v1/import", req_b, strlen(req_b), 6000, &a) : NULL;
    if (!exp) {
        const char *targets[2]; size_t nt = ssh_targets(cfg, pname, pc, targets); Buf py, sout, serr; buf_init(&py); buf_init(&sout); buf_init(&serr);
        buf_printf(&py, "python3 -c 'import json,os\ncp,kp=os.path.expanduser(\"~/.bs/config.json\"),os.path.expanduser(\"~/.bs/keys.json\")\nc=json.load(open(cp)) if os.path.exists(cp) else {}\nps={}\nfor k,v in (c.get(\"providers\") or {}).items():\n if isinstance(v,dict) and not v.get(\"sshTunnel\"):\n  pv=dict(v)\n  if isinstance(pv.get(\"headers\"),dict): pv[\"headers\"]={hk:\"••••\" for hk in pv[\"headers\"]}\n  ps[k]=pv\nprint(json.dumps({\"providers\":ps,\"openrouterModels\":c.get(\"openrouterModels\") or [],\"keys\":json.load(open(kp)) if (%s and os.path.exists(kp)) else {}}))'", with_keys ? "True" : "False");
        if (!run_ssh(targets, nt, py.data, NULL, 0, 8000, NULL, &sout, &serr)) exp = json_parse(&a, sout.data, sout.len, err, sizeof(err));
        buf_free(&py); buf_free(&sout); buf_free(&serr);
    }
    size_t n_loc = 0, n_api = 0, n_key = 0;
    if (want_local) for (size_t i = 0; i < pr.n_srvs; i++) {
        uint16_t port = pr.srvs[i].port; char pnm[64], ub[64];
        snprintf(pnm, sizeof(pnm), port == 11434 ? "%s-ollama" : port == 1234 ? "%s-lmstudio" : "%s-%u", pname, (unsigned)port);
        if (config_find_provider(cfg, pnm) && !force) continue;
        snprintf(ub, sizeof(ub), "http://127.0.0.1:%u/v1", (unsigned)port);
        ProviderConfig *np = add_prov_slot(cfg, pnm, ub, pr.srvs[i].n_models); np->n_models = pr.srvs[i].n_models;
        for (size_t m = 0; m < np->n_models; m++) np->models[m] = bs_strdup(pr.srvs[i].models[m]);
        np->no_key = true; np->has_tunnel = true; np->tunnel_host = bs_strdup(pname); np->tunnel_remote_host = bs_strdup("127.0.0.1"); np->tunnel_remote_port = port; n_loc++;
    }
    if (want_api && exp) {
        Json *ps = json_get(exp, "providers"), *orm = json_get(exp, "openrouterModels");
        if (ps && ps->kind == J_OBJ) for (size_t i = 0; i < ps->u.obj.len; i++) {
            const char *pn = ps->u.obj.items[i].key; Json *pv = ps->u.obj.items[i].val; const char *bu = pv ? json_str(pv, "baseURL", "") : "";
            if (!*bu || is_loopback_url(bu) || json_bool(pv, "native", false) || (config_find_provider(cfg, pn) && !force)) continue;
            Json *ma = json_get(pv, "models"); size_t mlen = (ma && ma->kind == J_ARR) ? ma->u.arr.len : 0;
            ProviderConfig *np = add_prov_slot(cfg, pn, bu, mlen); np->no_key = json_bool(pv, "noKey", false);
            const char *pr_s = json_str(pv, "preset", ""), *ke = json_str(pv, "keyEnv", ""), *ap = json_str(pv, "api", "");
            if (*pr_s) np->preset = bs_strdup(pr_s);
            if (*ke) np->key_env = bs_strdup(ke);
            if (*ap) np->api = bs_strdup(ap);
            for (size_t m = 0; m < mlen; m++) if (ma->u.arr.items[m]->kind == J_STR) np->models[np->n_models++] = bs_strdup(ma->u.arr.items[m]->u.str.s);
            Buf rj; buf_init(&rj); json_write(&rj, pv); np->raw_json = buf_take(&rj, NULL); n_api++;
        }
        if (orm && orm->kind == J_ARR) for (size_t i = 0; i < orm->u.arr.len; i++) if (orm->u.arr.items[i]->kind == J_STR) {
            const char *ms = orm->u.arr.items[i]->u.str.s; bool dup = false;
            for (size_t k = 0; k < cfg->n_openrouter_models; k++) if (!strcmp(cfg->openrouter_models[k], ms)) dup = true;
            if (!dup) { cfg->openrouter_models = realloc(cfg->openrouter_models, (cfg->n_openrouter_models + 1) * sizeof(char *)); cfg->openrouter_models[cfg->n_openrouter_models++] = bs_strdup(ms); }
        }
    }
    if (with_keys && exp) { Json *ks = json_get(exp, "keys"); if (ks && ks->kind == J_OBJ) for (size_t i = 0; i < ks->u.obj.len; i++) { const char *kn = ks->u.obj.items[i].key; Json *kv = ks->u.obj.items[i].val; if (kv && kv->kind == J_STR && kv->u.str.len) { char *cur = get_api_key(cfg, kn); if ((!cur || force) && !save_api_key(kn, kv->u.str.s)) n_key++; free(cur); } } }
    (void)config_save_user(cfg); buf_printf(out, "imported from %s [%s]: local=%zu api=%zu keys=%zu\n", pname, pr.transport, n_loc, n_api, n_key);
    free_probe(&pr); arena_free(&a); return 0;
}

void *tunnel_mgr_open(const BsConfig *cfg, const char *provider, char *out_url, size_t ucap, char *out_pin, size_t pcap, char *out_via, size_t vcap) {
    if (out_url && ucap) out_url[0] = '\0';
    if (out_pin && pcap) out_pin[0] = '\0';
    if (out_via && vcap) out_via[0] = '\0';
    if (!provider) return NULL;
    if (!strcmp(provider, "openrouter")) { snprintf(out_url, ucap, "%s", BS_OPENROUTER_BASE); return calloc(1, sizeof(TunnelMgr)); }
    const ProviderConfig *pc = cfg ? config_find_provider(cfg, provider) : NULL; if (!pc) return NULL;
    if (!pc->has_tunnel) { snprintf(out_url, ucap, "%s", pc->base_url ? pc->base_url : ""); return calloc(1, sizeof(TunnelMgr)); }
    const char *rhost = (pc->tunnel_remote_host && *pc->tunnel_remote_host) ? pc->tunnel_remote_host : "127.0.0.1";
    const PeerConfig *peer = config_find_peer(cfg, pc->tunnel_host); PeerCred cred;
    if (peer && resolve_peerd_cred(pc->tunnel_host, peer, &cred) && (!strcmp(rhost, "127.0.0.1") || !strcmp(rhost, "localhost")) && peerd_ok(&cred, "GET", "/v1/status", NULL, 0, 600)) {
        size_t ul = strlen(cred.url); while (ul > 0 && cred.url[ul - 1] == '/') ul--;
        snprintf(out_url, ucap, "%.*s/v1/proxy/%u/v1", (int)ul, cred.url, (unsigned)pc->tunnel_remote_port); snprintf(out_pin, pcap, "%s", cred.fp); snprintf(out_via, vcap, "peerd-tls"); return calloc(1, sizeof(TunnelMgr));
    }
    uint16_t lport = pc->tunnel_local_port;
    if (!lport) { int s = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in sa = {.sin_family = AF_INET, .sin_addr = {htonl(INADDR_LOOPBACK)}}; socklen_t sl = sizeof(sa); if (s >= 0 && !bind(s, (struct sockaddr *)&sa, sizeof(sa)) && !getsockname(s, (struct sockaddr *)&sa, &sl)) lport = ntohs(sa.sin_port); if (s >= 0) close(s); }
    if (!lport) return NULL;
    const char *targets[2]; size_t nt = ssh_targets(cfg, pc->tunnel_host, peer, targets);
    Buf cp; buf_init(&cp); ssh_ctrl_opt(&cp); char fwd[128]; snprintf(fwd, sizeof(fwd), "127.0.0.1:%u:%s:%u", (unsigned)lport, rhost, (unsigned)pc->tunnel_remote_port);
    for (size_t i = 0; i < nt; i++) {
        if (!valid_ssh_host(targets[i])) continue;
        pid_t pid = fork();
        if (!pid) { int dn = open("/dev/null", O_RDWR); if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); } char *argv[] = {"ssh", "-o", "BatchMode=yes", "-o", "ControlMaster=auto", "-o", "ControlPersist=10m", "-o", cp.data, "-o", "ConnectTimeout=5", "-o", "ExitOnForwardFailure=yes", "-N", "-L", fwd, (char *)targets[i], NULL}; execvp("ssh", argv); _exit(127); }
        if (pid < 0) continue;
        for (uint64_t dl = now_ms() + 5000; now_ms() < dl;) {
            int st = 0; if (waitpid(pid, &st, WNOHANG) != 0) break;
            int fd = socket(AF_INET, SOCK_STREAM, 0); struct sockaddr_in sa = {.sin_family = AF_INET, .sin_port = htons(lport), .sin_addr = {htonl(INADDR_LOOPBACK)}};
            if (fd >= 0 && !connect(fd, (struct sockaddr *)&sa, sizeof(sa))) { close(fd); buf_free(&cp); TunnelMgr *m = calloc(1, sizeof(TunnelMgr)); m->items = calloc(1, sizeof(TunChild)); m->items[0] = (TunChild){pid, lport}; m->n = 1; snprintf(out_url, ucap, "http://127.0.0.1:%u/v1", (unsigned)lport); snprintf(out_via, vcap, "ssh"); return m; }
            if (fd >= 0) close(fd);
            struct pollfd p = {-1, 0, 0}; (void)poll(&p, 0, 25);
        }
        kill(pid, SIGKILL); (void)waitpid(pid, NULL, 0);
    }
    buf_free(&cp); return NULL;
}
void tunnel_mgr_close(void *mgr_v) { TunnelMgr *m = (TunnelMgr *)mgr_v; if (!m) return; for (size_t i = 0; i < m->n; i++) { kill(m->items[i].pid, SIGTERM); (void)waitpid(m->items[i].pid, NULL, 0); } free(m->items); free(m); }

int peers_cli(int argc, char **argv) {
    int i0 = (argc > 0 && !strcmp(argv[0], "peers")) ? 1 : 0; const char *pos[8] = {0}, *f_ssh = NULL, *f_fb = NULL; size_t npos = 0;
    bool f_json = false, f_auto = false, f_imp = false, f_loc = false, f_api = false, f_wk = false, f_force = false, f_pull = false, f_push = false, f_cwd = false, f_all = false, f_tmp = false, f_dry = false;
    uint64_t f_since = 30; uint16_t f_port = BS_PEERD_DEFAULT_PORT;
    struct { const char *n; bool *v; } bf[] = {{"--json",&f_json},{"--auto-sync",&f_auto},{"--import",&f_imp},{"--local",&f_loc},{"--api",&f_api},{"--force",&f_force},{"--with-key",&f_wk},{"--with-keys",&f_wk},{"--pull",&f_pull},{"--push",&f_push},{"--cwd",&f_cwd},{"--all",&f_all},{"--include-tmp",&f_tmp},{"--dry-run",&f_dry}};
    for (int i = i0; i < argc; i++) {
        const char *a = argv[i]; bool matched = false;
        for (size_t k = 0; k < sizeof(bf) / sizeof(bf[0]); k++) if (!strcmp(a, bf[k].n)) { *bf[k].v = true; matched = true; break; }
        if (matched) continue;
        if (!strcmp(a, "--ssh") && i + 1 < argc) f_ssh = argv[++i];
        else if (!strcmp(a, "--fallback") && i + 1 < argc) f_fb = argv[++i];
        else if (!strcmp(a, "--since") && i + 1 < argc) f_since = strtoull(argv[++i], NULL, 10);
        else if (!strcmp(a, "--port") && i + 1 < argc) f_port = (uint16_t)strtoul(argv[++i], NULL, 10);
        else if (a[0] != '-' && npos < 8) pos[npos++] = a;
    }
    const char *sub = npos ? pos[0] : "list"; BsConfig cfg; config_init_defaults(&cfg); (void)config_load(&cfg, NULL, false); int rc = 0;
    if (!strcmp(sub, "list")) {
        if (!cfg.n_peers) printf(f_json ? "{}\n" : "no peers configured\n");
        else if (f_json) {
            Buf b; buf_init(&b); buf_push_c(&b, '{');
            for (size_t i = 0; i < cfg.n_peers; i++) {
                const PeerConfig *p = &cfg.peers[i];
                if (i) buf_push_c(&b, ',');
                buf_jstr(&b, p->name); buf_puts(&b, ":{\"ssh\":"); buf_jstr(&b, p->ssh);
                buf_puts(&b, ",\"fallbackSsh\":"); buf_jstr_or_null(&b, p->fallback_ssh);
                buf_puts(&b, ",\"remoteHome\":"); buf_jstr_or_null(&b, p->remote_home);
                buf_printf(&b, ",\"autoSync\":%s,\"lastSyncAt\":%llu", p->auto_sync ? "true" : "false", (unsigned long long)p->last_sync_at);
                buf_puts(&b, ",\"peerdUrl\":"); buf_jstr_or_null(&b, p->peerd_url);
                buf_puts(&b, ",\"peerdFingerprint\":"); buf_jstr_or_null(&b, p->peerd_fingerprint);
                buf_push_c(&b, '}');
            }
            buf_puts(&b, "}\n"); fputs(b.data, stdout); buf_free(&b);
        }
        else for (size_t i = 0; i < cfg.n_peers; i++) printf("%-12s %s %s%s\n", cfg.peers[i].name, cfg.peers[i].peerd_url ? "peerd" : "ssh", cfg.peers[i].peerd_url ? cfg.peers[i].peerd_url : cfg.peers[i].ssh, cfg.peers[i].auto_sync ? " · auto-sync" : "");
    } else if (!strcmp(sub, "add") && npos >= 2 && valid_peer_name(pos[1]) && valid_ssh_host(f_ssh ? f_ssh : pos[1])) {
        const char *ssh = f_ssh ? f_ssh : pos[1]; PeerConfig *np = NULL;
        for (size_t i = 0; i < cfg.n_peers; i++) if (!strcmp(cfg.peers[i].name, pos[1])) np = &cfg.peers[i];
        if (!np) { cfg.peers = realloc(cfg.peers, (cfg.n_peers + 1) * sizeof(PeerConfig)); np = &cfg.peers[cfg.n_peers++]; memset(np, 0, sizeof(*np)); np->name = bs_strdup(pos[1]); }
        free(np->ssh); free(np->fallback_ssh); np->ssh = bs_strdup(ssh); np->fallback_ssh = f_fb ? bs_strdup(f_fb) : NULL; np->auto_sync = f_auto;
        (void)config_save_user(&cfg); PeerProbe pr; probe_peer(&cfg, pos[1], np, &pr);
        if (pr.reachable) { if (*pr.home) { free(np->remote_home); np->remote_home = bs_strdup(pr.home); (void)config_save_user(&cfg); } printf("added peer %s (%s, %llums)\n", pos[1], pr.target, (unsigned long long)pr.latency_ms); }
        else printf("saved peer %s (offline: %s)\n", pos[1], pr.err);
        free_probe(&pr);
        if (f_imp || f_loc || f_api || f_wk) { Buf ib; buf_init(&ib); if (!import_from_peer(&cfg, pos[1], f_loc || f_imp || !f_api, f_api || f_imp || !f_loc, f_wk, f_force, &ib)) fputs(ib.data, stdout); buf_free(&ib); }
    } else if ((!strcmp(sub, "remove") || !strcmp(sub, "rm")) && npos >= 2) {
        for (size_t i = 0; i < cfg.n_peers; i++) if (!strcmp(cfg.peers[i].name, pos[1])) { free(cfg.peers[i].name); free(cfg.peers[i].ssh); free(cfg.peers[i].fallback_ssh); free(cfg.peers[i].remote_home); free(cfg.peers[i].peerd_url); free(cfg.peers[i].peerd_fingerprint); cfg.peers[i] = cfg.peers[--cfg.n_peers]; break; }
        (void)config_save_user(&cfg); printf("removed peer %s\n", pos[1]);
    } else if (!strcmp(sub, "status")) {
        if (!cfg.n_peers && !f_json) printf("no peers configured\n");
        Buf jb; buf_init(&jb); if (f_json) buf_push_c(&jb, '[');
        size_t jcnt = 0;
        for (size_t i = 0; i < cfg.n_peers; i++) {
            if (npos >= 2 && strcmp(cfg.peers[i].name, pos[1])) continue;
            PeerProbe pr; probe_peer(&cfg, cfg.peers[i].name, &cfg.peers[i], &pr);
            if (!pr.reachable) rc = 1;
            if (f_json) {
                if (jcnt++) buf_push_c(&jb, ',');
                buf_puts(&jb, "{\"peer\":"); buf_jstr(&jb, cfg.peers[i].name);
                buf_printf(&jb, ",\"reachable\":%s,\"target\":", pr.reachable ? "true" : "false"); buf_jstr_or_null(&jb, pr.target);
                buf_puts(&jb, ",\"transport\":"); buf_jstr_or_null(&jb, pr.transport);
                buf_printf(&jb, ",\"latencyMs\":%llu,\"os\":", (unsigned long long)pr.latency_ms); buf_jstr_or_null(&jb, pr.os);
                buf_puts(&jb, ",\"arch\":"); buf_jstr_or_null(&jb, pr.arch);
                buf_puts(&jb, ",\"version\":"); buf_jstr_or_null(&jb, pr.version);
                buf_puts(&jb, ",\"home\":"); buf_jstr_or_null(&jb, pr.home);
                buf_puts(&jb, ",\"servers\":[");
                for (size_t s = 0; s < pr.n_srvs; s++) {
                    if (s) buf_push_c(&jb, ',');
                    buf_printf(&jb, "{\"port\":%u,\"models\":[", (unsigned)pr.srvs[s].port);
                    for (size_t m = 0; m < pr.srvs[s].n_models; m++) { if (m) buf_push_c(&jb, ','); buf_jstr(&jb, pr.srvs[s].models[m]); }
                    buf_puts(&jb, "]}");
                }
                buf_puts(&jb, "],\"error\":"); buf_jstr_or_null(&jb, pr.err); buf_push_c(&jb, '}');
            } else if (!pr.reachable) printf("NO  %-12s %s\n", cfg.peers[i].name, pr.err);
            else printf("ok  %-12s %s [%s] (%llums · %s/%s · %s)\n", cfg.peers[i].name, pr.target, pr.transport, (unsigned long long)pr.latency_ms, pr.os, pr.arch, pr.version);
            free_probe(&pr);
        }
        if (f_json) { buf_puts(&jb, "]\n"); fputs(jb.data, stdout); }
        buf_free(&jb);
    } else if (!strcmp(sub, "import") && npos >= 2) { Buf ib; buf_init(&ib); bool ex = f_loc || f_api; rc = import_from_peer(&cfg, pos[1], ex ? f_loc : true, ex ? f_api : true, f_wk, f_force, &ib) ? 1 : 0; fputs(ib.data, stdout); buf_free(&ib); }
    else if (!strcmp(sub, "sync")) { char cwdbuf[PATH_MAX]; rc = peers_sync(&cfg, npos >= 2 ? pos[1] : NULL, f_pull, f_push, (f_cwd && getcwd(cwdbuf, sizeof(cwdbuf))) ? cwdbuf : NULL, f_all, f_since, f_tmp, f_dry, f_json, NULL) ? 1 : 0; }
    else if (!strcmp(sub, "daemon")) {
        const char *op = npos >= 2 ? pos[1] : "status"; Buf msg; buf_init(&msg);
        if (!strcmp(op, "install")) { rc = install_daemon_service(f_port, &msg) ? 1 : 0; printf("%s\n", msg.data); }
        else if (!strcmp(op, "pair") && npos >= 3) { rc = pair_peerd(pos[2], f_port, &msg) ? 1 : 0; printf("%s\n", msg.data); }
        else {
            BsPaths bp; bs_paths_get(&bp); Arena a; arena_init(&a, 4096); Json *st = read_json_obj(&a, bp.peer_tokens_file, 1024 * 1024); const char *fp = st ? json_str(st, "fingerprint", "") : ""; Json *ps = st ? json_get(st, "peers") : NULL;
            if (f_json) {
                Buf jb; buf_init(&jb);
                buf_puts(&jb, "{\"localFingerprint\":"); buf_jstr_or_null(&jb, fp);
                buf_printf(&jb, ",\"initialized\":%s,\"peers\":{", *fp ? "true" : "false");
                if (ps && ps->kind == J_OBJ) for (size_t i = 0; i < ps->u.obj.len; i++) {
                    if (i) buf_push_c(&jb, ',');
                    buf_jstr(&jb, ps->u.obj.items[i].key);
                    buf_puts(&jb, ":{\"url\":"); buf_jstr_or_null(&jb, json_str(ps->u.obj.items[i].val, "url", ""));
                    buf_puts(&jb, ",\"fingerprint\":"); buf_jstr_or_null(&jb, json_str(ps->u.obj.items[i].val, "fingerprint", ""));
                    buf_push_c(&jb, '}');
                }
                buf_puts(&jb, "}}\n"); fputs(jb.data, stdout); buf_free(&jb);
            } else {
                printf("local fingerprint: %s\n", *fp ? fp : "(uninitialized)");
                if (ps && ps->kind == J_OBJ) for (size_t i = 0; i < ps->u.obj.len; i++) printf("paired peer %-12s %s (%.16s...)\n", ps->u.obj.items[i].key, json_str(ps->u.obj.items[i].val, "url", ""), json_str(ps->u.obj.items[i].val, "fingerprint", ""));
            }
            arena_free(&a);
        }
        buf_free(&msg);
    } else { fprintf(stderr, "%s peers: invalid subcommand or arguments\n", BS_COMMAND); rc = 1; }
    config_free(&cfg); return rc;
}
