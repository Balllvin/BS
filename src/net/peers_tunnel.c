#include "bs_agent.h"
#include <arpa/inet.h>
#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

typedef struct { pid_t pid; uint16_t port; } TunChild;
typedef struct { TunChild *items; size_t n; } TunnelMgr;

bool peers_valid_peer_name(const char *s) {
    if (!s || !*s || strlen(s) > 32 || s[0] == '-') return false;
    for (; *s; s++) if (!isalnum((unsigned char)*s) && *s != '-' && *s != '_' && *s != '.') return false;
    return true;
}

bool peers_valid_ssh_host(const char *s) {
    if (!s || !*s || strlen(s) > 128 || s[0] == '-') return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++)
        if (isspace(*p) || iscntrl(*p) || strchr(";|&`$", *p)) return false;
    return true;
}

static void ssh_ctrl_opt(Buf *out) {
    BsPaths bp; bs_paths_get(&bp); Buf d; buf_init(&d);
    buf_printf(&d, "%s/cache/ssh", bp.bs_home);
    (void)ensure_dir_p(d.data, 0700); (void)chmod(d.data, 0700);
    buf_printf(out, "ControlPath=%s/cm-%%C", d.data);
    buf_free(&d);
}

int peers_run_proc_io(char *const argv[], const void *in_d, size_t in_l, int to_ms, Buf *out, Buf *err_b) {
    int p_in[2] = { -1, -1 }, p_out[2] = { -1, -1 }, p_err[2] = { -1, -1 };
    if ((in_d && pipe(p_in)) || pipe(p_out) || pipe(p_err)) {
        for (int i = 0; i < 2; i++) { if (p_in[i] >= 0) close(p_in[i]); if (p_out[i] >= 0) close(p_out[i]); if (p_err[i] >= 0) close(p_err[i]); }
        return -1;
    }
    int pf_all[6] = { p_in[0], p_in[1], p_out[0], p_out[1], p_err[0], p_err[1] };
    for (int i = 0; i < 6; i++) if (pf_all[i] >= 0) (void)fcntl(pf_all[i], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) { for (int i = 0; i < 6; i++) if (pf_all[i] >= 0) close(pf_all[i]); return -1; }
    if (!pid) {
        (void)setpgid(0, 0); signal(SIGPIPE, SIG_DFL);
        if (in_d) { dup2(p_in[0], 0); close(p_in[0]); close(p_in[1]); }
        else { int dn = open("/dev/null", O_RDONLY); if (dn >= 0) { dup2(dn, 0); if (dn > 2) close(dn); } }
        dup2(p_out[1], 1); dup2(p_err[1], 2); close(p_out[0]); close(p_out[1]); close(p_err[0]); close(p_err[1]);
        execvp(argv[0], argv); _exit(127);
    }
    (void)setpgid(pid, pid);
    void (*old_sp)(int) = in_d ? signal(SIGPIPE, SIG_IGN) : SIG_DFL;
    if (in_d) { close(p_in[0]); fcntl(p_in[1], F_SETFL, O_NONBLOCK); }
    close(p_out[1]); close(p_err[1]); fcntl(p_out[0], F_SETFL, O_NONBLOCK); fcntl(p_err[0], F_SETFL, O_NONBLOCK);
    size_t ioff = 0; int fds[3] = { in_d ? p_in[1] : -1, p_out[0], p_err[0] };
    for (uint64_t dl = now_mono_ms() + (uint64_t)(to_ms > 0 ? to_ms : 8000); fds[0] >= 0 || fds[1] >= 0 || fds[2] >= 0;) {
        struct pollfd pf[3]; nfds_t nf = 0; int map[3];
        for (int k = 0; k < 3; k++) if (fds[k] >= 0) { pf[nf] = (struct pollfd){ fds[k], k ? POLLIN : POLLOUT, 0 }; map[nf++] = k; }
        uint64_t t = now_mono_ms(); if (t >= dl) { kill(-pid, SIGKILL); break; }
        int prc = poll(pf, nf, (dl - t > (uint64_t)INT_MAX) ? INT_MAX : (int)(dl - t));
        if (prc <= 0) { if (prc < 0 && errno == EINTR) continue; kill(-pid, SIGKILL); break; }
        for (nfds_t i = 0; i < nf; i++) {
            short rev = pf[i].revents; int k = map[i];
            if (!rev) continue;
            if (!k) {
                if (rev & (POLLERR | POLLHUP | POLLNVAL)) { close(fds[0]); fds[0] = -1; continue; }
                if (!(rev & POLLOUT)) continue;
                ssize_t w = (ioff < in_l) ? write(fds[0], (const char *)in_d + ioff, in_l - ioff) : 0;
                if (w > 0) ioff += (size_t)w;
                if (ioff >= in_l || (w < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { close(fds[0]); fds[0] = -1; }
            } else if (rev & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                char tmp[8192]; ssize_t n = read(fds[k], tmp, sizeof(tmp));
                if (n > 0) buf_push(k == 1 ? out : err_b, tmp, (size_t)n);
                else if (!n || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { close(fds[k]); fds[k] = -1; }
            }
        }
    }
    for (int i = 0; i < 3; i++) if (fds[i] >= 0) close(fds[i]);
    if (in_d && old_sp != SIG_IGN) signal(SIGPIPE, old_sp);
    int st = 0; while (waitpid(pid, &st, 0) < 0) if (errno != EINTR) return -1;
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

size_t peers_ssh_targets(const BsConfig *cfg, const char *name, const PeerConfig *peer, const char *out[2]) {
    size_t n = 0;
    const PeerConfig *p = peer ? peer : (cfg && name ? config_find_peer(cfg, name) : NULL);
    if (p) {
        if (p->ssh && *p->ssh) out[n++] = p->ssh;
        if (p->fallback_ssh && *p->fallback_ssh && (!n || strcmp(out[0], p->fallback_ssh)))
            out[n++] = p->fallback_ssh;
    } else if (name && peers_valid_ssh_host(name)) out[n++] = name;
    return n;
}

int peers_run_ssh(const char *const *targets, size_t nt, const char *rcmd,
                  const void *in_d, size_t in_l, int to_ms,
                  char matched[128], Buf *out, Buf *err_b) {
    Buf cp; buf_init(&cp); ssh_ctrl_opt(&cp); int rc = -1;
    for (size_t i = 0; i < nt; i++) {
        if (!peers_valid_ssh_host(targets[i])) continue;
        buf_clear(out); buf_clear(err_b);
        char *argv[] = {
            "ssh", "-o", "BatchMode=yes", "-o", "ControlMaster=auto", "-o", "ControlPersist=10m",
            "-o", cp.data, "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=15",
            "-o", "ServerAliveCountMax=3", "-o", "TCPKeepAlive=yes", (char *)targets[i], (char *)rcmd, NULL
        };
        if (!peers_run_proc_io(argv, in_d, in_l, to_ms, out, err_b)) {
            if (matched) snprintf(matched, 128, "%s", targets[i]);
            rc = 0; break;
        }
    }
    buf_free(&cp);
    return rc;
}

bool peers_resolve_cred(const char *name, const PeerConfig *peer, PeerCred *out) {
    memset(out, 0, sizeof(*out));
    if (!name) return false;
    BsPaths bp; bs_paths_get(&bp); Arena a; arena_init(&a, 4096);
    Json *st = json_parse_file_obj(&a, bp.peer_tokens_file, 1024 * 1024);
    Json *ps = st ? json_get(st, "peers") : NULL, *c = ps ? json_get(ps, name) : NULL;
    if (c) {
        snprintf(out->token, sizeof(out->token), "%s", json_str(c, "token", ""));
        snprintf(out->fp, sizeof(out->fp), "%s", json_str(c, "fingerprint", ""));
        snprintf(out->url, sizeof(out->url), "%s", json_str(c, "url", ""));
    }
    if ((!out->url[0] || !out->fp[0]) && peer && peer->peerd_url && peer->peerd_fingerprint) {
        snprintf(out->url, sizeof(out->url), "%s", peer->peerd_url);
        snprintf(out->fp, sizeof(out->fp), "%s", peer->peerd_fingerprint);
    }
    arena_free(&a);
    return out->token[0] && out->fp[0] && out->url[0];
}

int peers_peerd_http(const PeerCred *c, const char *m, const char *path,
                     const void *b, size_t bl, int to, HttpResponse *r) {
    Buf url, auth; buf_init(&url); buf_init(&auth);
    size_t ul = strlen(c->url); while (ul > 0 && c->url[ul - 1] == '/') ul--;
    buf_printf(&url, "%.*s%s", (int)ul, c->url, path);
    buf_printf(&auth, "Bearer %s", c->token);
    HttpHeader hdrs[2] = { { "Authorization", auth.data }, { "Content-Type", "application/json" } };
    int rc = http_request(m, url.data, hdrs, b ? 2 : 1, b, bl, c->fp, to, r);
    buf_free(&url); buf_free(&auth);
    return rc;
}

Json *peers_peerd_json(const PeerCred *c, const char *m, const char *p,
                       const void *b, size_t bl, int to, Arena *a) {
    HttpResponse hr; Json *res = NULL; char err[64];
    if (!peers_peerd_http(c, m, p, b, bl, to, &hr) && hr.status >= 200 && hr.status < 300) {
        Json *j = json_parse(a, hr.body.data, hr.body.len, err, sizeof(err));
        if (j && j->kind == J_OBJ) res = j;
    }
    http_response_free(&hr);
    return res;
}

bool peers_peerd_ok(const PeerCred *c, const char *m, const char *p, const void *b, size_t bl, int to) {
    HttpResponse hr;
    bool ok = !peers_peerd_http(c, m, p, b, bl, to, &hr) && hr.status >= 200 && hr.status < 300;
    http_response_free(&hr);
    return ok;
}

void peers_free_probe(PeerProbe *pr) {
    for (size_t i = 0; i < pr->n_srvs; i++) str_list_free(pr->srvs[i].models, pr->srvs[i].n_models);
    free(pr->srvs); pr->srvs = NULL; pr->n_srvs = 0;
}

static void parse_probe_json(const Json *v, PeerProbe *pr) {
    if (!v || v->kind != J_OBJ) return;
    snprintf(pr->os, sizeof(pr->os), "%s", json_str(v, "os", ""));
    snprintf(pr->arch, sizeof(pr->arch), "%s", json_str(v, "arch", ""));
    snprintf(pr->home, sizeof(pr->home), "%s", json_str(v, "home", ""));
    snprintf(pr->version, sizeof(pr->version), !strncmp(pr->transport, "peerd", 5) ? "BS %s" : "%s",
             json_str(v, "version", ""));
    Json *arr = json_get(v, "servers");
    if (!arr || arr->kind != J_ARR || !arr->u.arr.len) return;
    pr->srvs = calloc(arr->u.arr.len, sizeof(PeerSrv));
    for (size_t i = 0; i < arr->u.arr.len && pr->srvs; i++) {
        Json *it = arr->u.arr.items[i], *ma = json_get(it, "models");
        uint16_t port = (uint16_t)json_i64(it, "port", 0);
        if (!port || !ma || ma->kind != J_ARR) continue;
        char **ms = calloc(ma->u.arr.len, sizeof(char *)); size_t nm = 0;
        for (size_t m = 0; m < ma->u.arr.len && ms; m++)
            if (ma->u.arr.items[m]->kind == J_STR && ma->u.arr.items[m]->u.str.len)
                ms[nm++] = bs_strdup(ma->u.arr.items[m]->u.str.s);
        pr->srvs[pr->n_srvs++] = (PeerSrv){ port, ms, nm };
    }
}

void peers_probe_peer(const BsConfig *cfg, const char *name, const PeerConfig *peer, PeerProbe *pr) {
    memset(pr, 0, sizeof(*pr)); PeerCred cred; uint64_t t0 = now_mono_ms();
    if (peers_resolve_cred(name, peer, &cred)) {
        Arena a; arena_init(&a, 4096);
        Json *v = peers_peerd_json(&cred, "GET", "/v1/status", NULL, 0, 1500, &a);
        if (v) {
            pr->reachable = true; pr->latency_ms = now_mono_ms() - t0;
            snprintf(pr->target, sizeof(pr->target), "%s", cred.url);
            snprintf(pr->transport, sizeof(pr->transport), "peerd-tls");
            parse_probe_json(v, pr); arena_free(&a); return;
        }
        arena_free(&a);
    }
    const char *targets[2]; size_t nt = peers_ssh_targets(cfg, name, peer, targets);
    if (!nt) { snprintf(pr->err, sizeof(pr->err), "no SSH target"); return; }
    static const char *k_probe_py =
        "python3 -c 'import json,os,platform,subprocess,urllib.request\n"
        "os.environ[\"PATH\"]=\"/opt/homebrew/bin:/usr/local/bin:\"+os.environ.get(\"PATH\",\"\")\nver=\"\"\n"
        "for b in [os.path.expanduser(\"~/.local/bin/bscode\"),\"bscode\"]:\n"
        " try:\n  r=subprocess.run([b,\"--version\"],capture_output=True,text=True,timeout=3)\n"
        "  if r.returncode==0 and r.stdout.strip(): ver=r.stdout.strip();break\n except Exception: pass\nsrvs=[]\n"
        "for p in [8098,8766,8097,8199,8080,11434,1234]:\n try:\n"
        "  with urllib.request.urlopen(f\"http://127.0.0.1:{p}/v1/models\",timeout=0.4) as r:\n"
        "   ms=[m[\"id\"] for m in json.loads(r.read().decode(\"utf-8\",\"ignore\")).get(\"data\",[]) if isinstance(m,dict) and m.get(\"id\")];\n"
        "   if ms: srvs.append({\"port\":p,\"models\":ms})\n except Exception: pass\n"
        "print(json.dumps({\"os\":platform.system().lower(),\"arch\":platform.machine(),\"version\":ver,\"home\":os.path.expanduser(\"~\"),\"servers\":srvs}))'";
    Buf out, err_b; buf_init(&out); buf_init(&err_b); t0 = now_mono_ms(); char matched[128] = {0};
    if (!peers_run_ssh(targets, nt, k_probe_py, NULL, 0, 8000, matched, &out, &err_b)) {
        Arena a; arena_init(&a, 4096); char err[64];
        Json *v = json_parse(&a, out.data, out.len, err, sizeof(err));
        pr->reachable = true; pr->latency_ms = now_mono_ms() - t0;
        snprintf(pr->target, sizeof(pr->target), "%s", matched);
        snprintf(pr->transport, sizeof(pr->transport), "ssh");
        parse_probe_json(v, pr); arena_free(&a);
    } else {
        snprintf(pr->target, sizeof(pr->target), "%s", targets[0]);
        snprintf(pr->transport, sizeof(pr->transport), "ssh");
        if (err_b.len) { trim_ascii(err_b.data); snprintf(pr->err, sizeof(pr->err), "%s", err_b.data); }
        else snprintf(pr->err, sizeof(pr->err), "unreachable");
    }
    buf_free(&out); buf_free(&err_b);
}

void peers_status_summary(const BsConfig *cfg, Buf *out) {
    if (!cfg || !out) return;
    for (size_t i = 0; i < cfg->n_peers; i++) {
        PeerProbe pr; peers_probe_peer(cfg, cfg->peers[i].name, &cfg->peers[i], &pr);
        if (pr.reachable)
            buf_printf(out, "ok   peer %s: %s [%s] (%llums)\n", cfg->peers[i].name,
                       pr.target, pr.transport, (unsigned long long)pr.latency_ms);
        else buf_printf(out, "NO   peer %s: %s\n", cfg->peers[i].name, pr.err);
        peers_free_probe(&pr);
    }
}

/* ---------- Daemon Install & Pairing ---------- */

static void xml_esc(Buf *b, const char *s) {
    for (; s && *s; s++) {
        if (*s == '&') buf_puts(b, "&amp;"); else if (*s == '<') buf_puts(b, "&lt;");
        else if (*s == '>') buf_puts(b, "&gt;"); else if (*s == '"') buf_puts(b, "&quot;");
        else buf_push_c(b, *s);
    }
}
static void sd_quote(Buf *b, const char *s) {
    buf_push_c(b, '"');
    for (; s && *s; s++) {
        if (*s == '\\' || *s == '"') { buf_push_c(b, '\\'); buf_push_c(b, *s); }
        else if (*s == '%') buf_puts(b, "%%");
        else buf_push_c(b, *s);
    }
    buf_push_c(b, '"');
}
int peers_install_daemon(uint16_t port, Buf *msg) {
    char exe[PATH_MAX] = BS_COMMAND;
#if defined(__APPLE__)
    uint32_t sz = sizeof(exe); if (_NSGetExecutablePath(exe, &sz) != 0) snprintf(exe, sizeof(exe), BS_COMMAND);
#else
    ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1); if (rl > 0) exe[rl] = '\0';
#endif
    BsPaths bp; bs_paths_get(&bp);
    Buf body, path, out, err_b; buf_init(&body); buf_init(&path); buf_init(&out); buf_init(&err_b);
    int rc = -1;
#if defined(__APPLE__)
    buf_printf(&path, "%s/Library/LaunchAgents", bp.home);
    (void)ensure_dir_p(path.data, 0755);
    buf_puts(&path, "/com.balllvin.bscode-peerd.plist");
    (void)ensure_dir_p(bp.logs_dir, 0755);
    buf_puts(&body, "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
                    "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
                    "<plist version=\"1.0\"><dict><key>Label</key><string>com.balllvin.bscode-peerd</string>"
                    "<key>ProgramArguments</key><array><string>");
    xml_esc(&body, exe);
    buf_printf(&body, "</string><string>peerd</string><string>--bind</string><string>0.0.0.0:%u</string></array>"
                      "<key>RunAtLoad</key><true/><key>KeepAlive</key><true/><key>StandardOutPath</key><string>", (unsigned)port);
    xml_esc(&body, bp.logs_dir); buf_puts(&body, "/peerd.log</string><key>StandardErrorPath</key><string>");
    xml_esc(&body, bp.logs_dir); buf_puts(&body, "/peerd.log</string></dict></plist>\n");
    if (!write_atomic(path.data, body.data, body.len, 0644)) {
        char *a1[] = { "launchctl", "unload", "-w", path.data, NULL };
        char *a2[] = { "launchctl", "load", "-w", path.data, NULL };
        (void)peers_run_proc_io(a1, NULL, 0, 5000, &out, &err_b);
        rc = peers_run_proc_io(a2, NULL, 0, 5000, &out, &err_b);
        if (!rc) buf_printf(msg, "installed and started launchd agent %s", path.data);
    }
#else
    buf_printf(&path, "%s/.config/systemd/user", bp.home);
    (void)ensure_dir_p(path.data, 0755);
    buf_puts(&path, "/bscode-peerd.service");
    buf_printf(&body, "[Unit]\nDescription=%s peer mesh daemon\nAfter=network-online.target\n\n[Service]\nExecStart=", BS_COMMAND);
    sd_quote(&body, exe);
    buf_printf(&body, " peerd --bind 0.0.0.0:%u\nRestart=always\nRestartSec=2\n\n[Install]\nWantedBy=default.target\n", (unsigned)port);
    if (!write_atomic(path.data, body.data, body.len, 0644)) {
        char *a1[] = { "systemctl", "--user", "daemon-reload", NULL };
        char *a2[] = { "systemctl", "--user", "enable", "--now", "bscode-peerd.service", NULL };
        (void)peers_run_proc_io(a1, NULL, 0, 5000, &out, &err_b);
        rc = peers_run_proc_io(a2, NULL, 0, 5000, &out, &err_b);
        if (!rc) buf_printf(msg, "installed and started systemd user unit %s", path.data);
    }
#endif
    (void)sd_quote; (void)xml_esc;
    if (rc) buf_puts(msg, err_b.len ? err_b.data : "daemon install failed");
    buf_free(&body); buf_free(&path); buf_free(&out); buf_free(&err_b);
    return rc;
}

int peers_pair_peerd(const char *peer_name, uint16_t port, Buf *msg) {
    BsConfig cfg; config_init_defaults(&cfg); (void)config_load(&cfg, NULL, false);
    const PeerConfig *pc = config_find_peer(&cfg, peer_name);
    if (!pc) { config_free(&cfg); buf_printf(msg, "no peer %s", peer_name); return -1; }
    const char *targets[2]; size_t nt = peers_ssh_targets(&cfg, peer_name, pc, targets);
    Buf cmd, out, err_b; buf_init(&cmd); buf_init(&out); buf_init(&err_b);
    char matched[128] = {0}, err[64];
    buf_printf(&cmd, "export PATH=/opt/homebrew/bin:/usr/local/bin:$HOME/.local/bin:$PATH; B=$(command -v bscode 2>/dev/null || echo \"$HOME/.local/bin/bscode\"); \"$B\" peerd-cred --port %u",
               (unsigned)port);
    int rc = -1; Arena a; arena_init(&a, 4096);
    if (peers_run_ssh(targets, nt, cmd.data, NULL, 0, 8000, matched, &out, &err_b)) {
        buf_printf(msg, "ssh failed: %s", err_b.len ? err_b.data : "unreachable");
        goto done;
    }
    Json *v = json_parse(&a, out.data, out.len, err, sizeof(err));
    const char *tok = v ? json_str(v, "token", "") : "", *fp = v ? json_str(v, "fingerprint", "") : "";
    if (!*tok || !*fp) { buf_puts(msg, "bad peerd-cred output"); goto done; }
    char host_ip[128]; snprintf(host_ip, sizeof(host_ip), "%s", matched);
    buf_clear(&out); buf_clear(&err_b); char *gargv[] = { "ssh", "-G", matched, NULL };
    if (!peers_run_proc_io(gargv, NULL, 0, 3000, &out, &err_b) && out.len) {
        for (char *ln = out.data, *nl; ln && *ln; ln = nl ? nl + 1 : NULL) {
            nl = strchr(ln, '\n'); if (nl) *nl = '\0';
            if (!strncmp(ln, "hostname ", 9)) {
                char *ip = ln + 9; trim_ascii(ip);
                if (*ip) snprintf(host_ip, sizeof(host_ip), "%s", ip);
                break;
            }
        }
    }
    PeerCred cred = {0}; snprintf(cred.token, sizeof(cred.token), "%s", tok); snprintf(cred.fp, sizeof(cred.fp), "%s", fp);
    snprintf(cred.url, sizeof(cred.url), "https://%s:%u", host_ip, (unsigned)port);
    BsPaths bp; bs_paths_get(&bp); Json *store = json_parse_file_obj(&a, bp.peer_tokens_file, 1024 * 1024);
    if (!store) store = json_new_obj(&a);
    Json *peers = json_get(store, "peers");
    if (!peers || peers->kind != J_OBJ) { peers = json_new_obj(&a); json_obj_set(&a, store, "peers", peers); }
    Json *ent = json_new_obj(&a);
    json_obj_set(&a, ent, "token", json_new_str(&a, cred.token)); json_obj_set(&a, ent, "fingerprint", json_new_str(&a, cred.fp));
    json_obj_set(&a, ent, "url", json_new_str(&a, cred.url)); json_obj_set(&a, peers, peer_name, ent);
    buf_clear(&out); json_write(&out, store); buf_push_c(&out, '\n'); (void)write_atomic(bp.peer_tokens_file, out.data, out.len, 0600);
    for (size_t i = 0; i < cfg.n_peers; i++) if (!strcmp(cfg.peers[i].name, peer_name)) {
        free(cfg.peers[i].peerd_url); free(cfg.peers[i].peerd_fingerprint);
        cfg.peers[i].peerd_url = bs_strdup(cred.url); cfg.peers[i].peerd_fingerprint = bs_strdup(cred.fp);
    }
    (void)config_save_user(&cfg);
    if (peers_peerd_ok(&cred, "GET", "/v1/status", NULL, 0, 1500)) { buf_printf(msg, "paired peerd %s: %s (%.16s...)", peer_name, cred.url, cred.fp); rc = 0; }
    else buf_printf(msg, "paired credentials from SSH but direct TLS %s failed; SSH fallback stays active", cred.url);
done: arena_free(&a); buf_free(&cmd); buf_free(&out); buf_free(&err_b); config_free(&cfg); return rc;
}

/* ---------- Tunnel Manager ---------- */

void *tunnel_mgr_open(const BsConfig *cfg, const char *provider, char *out_url, size_t ucap,
                      char *out_pin, size_t pcap, char *out_token, size_t tcap, char *out_via, size_t vcap) {
    if (out_url && ucap) out_url[0] = '\0';
    if (out_pin && pcap) out_pin[0] = '\0';
    if (out_token && tcap) out_token[0] = '\0';
    if (out_via && vcap) out_via[0] = '\0';
    if (!provider) return NULL;
    if (!strcmp(provider, "openrouter")) {
        snprintf(out_url, ucap, "%s", BS_OPENROUTER_BASE);
        return calloc(1, sizeof(TunnelMgr));
    }
    const ProviderConfig *pc = cfg ? config_find_provider(cfg, provider) : NULL;
    if (!pc) return NULL;
    if (!pc->has_tunnel) {
        snprintf(out_url, ucap, "%s", pc->base_url ? pc->base_url : "");
        return calloc(1, sizeof(TunnelMgr));
    }
    const char *rhost = (pc->tunnel_remote_host && *pc->tunnel_remote_host) ? pc->tunnel_remote_host : "127.0.0.1";
    const PeerConfig *peer = config_find_peer(cfg, pc->tunnel_host); PeerCred cred;
    if (peer && peers_resolve_cred(pc->tunnel_host, peer, &cred) &&
        (!strcmp(rhost, "127.0.0.1") || !strcmp(rhost, "localhost")) &&
        peers_peerd_ok(&cred, "GET", "/v1/status", NULL, 0, 2000)) {
        size_t ul = strlen(cred.url); while (ul > 0 && cred.url[ul - 1] == '/') ul--;
        snprintf(out_url, ucap, "%.*s/v1/proxy/%u/v1", (int)ul, cred.url, (unsigned)pc->tunnel_remote_port);
        snprintf(out_pin, pcap, "%s", cred.fp);
        if (out_token && tcap) snprintf(out_token, tcap, "%s", cred.token);
        snprintf(out_via, vcap, "peerd-tls");
        return calloc(1, sizeof(TunnelMgr));
    }
    uint16_t lport = pc->tunnel_local_port;
    if (!lport) {
        int s = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr = { htonl(INADDR_LOOPBACK) } };
        socklen_t sl = sizeof(sa);
        if (s >= 0 && !bind(s, (struct sockaddr *)&sa, sizeof(sa)) &&
            !getsockname(s, (struct sockaddr *)&sa, &sl)) lport = ntohs(sa.sin_port);
        if (s >= 0) close(s);
    }
    if (!lport) return NULL;
    const char *targets[2]; size_t nt = peers_ssh_targets(cfg, pc->tunnel_host, peer, targets);
    char fwd[128]; snprintf(fwd, sizeof(fwd), "127.0.0.1:%u:%s:%u",
                            (unsigned)lport, rhost, (unsigned)pc->tunnel_remote_port);
    for (size_t i = 0; i < nt; i++) {
        if (!peers_valid_ssh_host(targets[i])) continue;
        pid_t pid = fork();
        if (!pid) {
            (void)setpgid(0, 0); signal(SIGPIPE, SIG_DFL);
            int dn = open("/dev/null", O_RDWR);
            if (dn >= 0) { dup2(dn, 0); dup2(dn, 1); dup2(dn, 2); if (dn > 2) close(dn); }
            long maxfd = sysconf(_SC_OPEN_MAX); int lim = (maxfd > 3 && maxfd <= 1024) ? (int)maxfd : 1024;
            for (int f = 3; f < lim; f++) close(f);
            char *argv[] = {
                "ssh", "-o", "BatchMode=yes", "-o", "ControlMaster=no", "-o", "ControlPath=none",
                "-o", "ConnectTimeout=5", "-o", "ServerAliveInterval=15", "-o", "ServerAliveCountMax=3",
                "-o", "TCPKeepAlive=yes", "-o", "ExitOnForwardFailure=yes", "-N", "-L", fwd, (char *)targets[i], NULL
            };
            execvp("ssh", argv); _exit(127);
        }
        if (pid < 0) continue;
        (void)setpgid(pid, pid);
        for (uint64_t dl = now_mono_ms() + 5000; now_mono_ms() < dl;) {
            int st = 0; if (waitpid(pid, &st, WNOHANG) != 0) break;
            int fd = socket(AF_INET, SOCK_STREAM, 0);
            struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons(lport), .sin_addr = { htonl(INADDR_LOOPBACK) } };
            if (fd >= 0 && !connect(fd, (struct sockaddr *)&sa, sizeof(sa))) {
                close(fd); TunnelMgr *m = calloc(1, sizeof(TunnelMgr)); m->items = calloc(1, sizeof(TunChild));
                m->items[0] = (TunChild){ pid, lport }; m->n = 1;
                snprintf(out_url, ucap, "http://127.0.0.1:%u/v1", (unsigned)lport); snprintf(out_via, vcap, "ssh");
                return m;
            }
            if (fd >= 0) close(fd);
            struct pollfd p = { -1, 0, 0 }; (void)poll(&p, 0, 25);
        }
        kill(-pid, SIGKILL); (void)waitpid(pid, NULL, 0);
    }
    return NULL;
}

void tunnel_mgr_close(void *mgr_v) {
    TunnelMgr *m = (TunnelMgr *)mgr_v;
    if (!m) return;
    for (size_t i = 0; i < m->n; i++) {
        pid_t p = m->items[i].pid; kill(-p, SIGTERM);
        int st = 0; uint64_t dl = now_mono_ms() + 1500;
        while (waitpid(p, &st, WNOHANG) == 0 && now_mono_ms() < dl) { struct pollfd pf = { -1, 0, 0 }; (void)poll(&pf, 0, 20); }
        kill(-p, SIGKILL); (void)waitpid(p, &st, 0);
    }
    free(m->items); free(m);
}

int peerd_ensure_creds(char out_tok[65], char out_fp[65], Buf *cert_pem, Buf *key_pem) {
    bs_ensure_home(); BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 4096);
    Json *store = json_parse_file_obj(&a, p.peer_tokens_file, 1024 * 1024); if (!store) store = json_new_obj(&a);
    const char *cur_tok = json_str(store, "serverToken", ""); bool dirty = strlen(cur_tok) < 32;
    if (dirty) { gen_random_hex(32, out_tok); json_obj_set(&a, store, "serverToken", json_new_str(&a, out_tok)); }
    else snprintf(out_tok, 65, "%s", cur_tok);
    buf_clear(cert_pem); buf_clear(key_pem);
    if (read_file_buf(p.peerd_cert, 256*1024, cert_pem) || !cert_pem->len ||
        read_file_buf(p.peerd_key, 256*1024, key_pem) || !key_pem->len || bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp)) {
        char hn[128] = "bscode-peer";
        if (!gethostname(hn, sizeof(hn) - 1) && hn[0]) { hn[sizeof(hn)-1] = '\0'; for (char *c = hn; *c; c++) if (!isalnum((unsigned char)*c) && *c != '-' && *c != '.') *c = '-'; }
        else snprintf(hn, sizeof(hn), "bscode-peer");
        Buf san, ct, kt; buf_init(&san); buf_init(&ct); buf_init(&kt);
        buf_printf(&san, "subjectAltName=DNS:localhost,IP:127.0.0.1,DNS:%s,DNS:%s.local", hn, hn);
        buf_printf(&ct, "%s.tmp.%d", p.peerd_cert, (int)getpid()); buf_printf(&kt, "%s.tmp.%d", p.peerd_key, (int)getpid());
        char *av[] = { "openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:P-256",
                       "-nodes", "-days", "3650", "-subj", "/CN=bscode-peer", "-addext", san.data, "-keyout", kt.data, "-out", ct.data, NULL };
        int ec = -1;
        int ok = (!bs_run_argv(av, NULL, NULL, 10000, 16384, NULL, &ec) && ec == 0 &&
                  !read_file_buf(ct.data, 256*1024, cert_pem) && !read_file_buf(kt.data, 256*1024, key_pem) &&
                  !bs_tls_cert_fingerprint_pem(cert_pem->data, out_fp) &&
                  !write_atomic(p.peerd_cert, cert_pem->data, cert_pem->len, 0600) &&
                  !write_atomic(p.peerd_key, key_pem->data, key_pem->len, 0600)) ? 0 : -1;
        unlink(ct.data); unlink(kt.data); buf_free(&san); buf_free(&ct); buf_free(&kt);
        if (ok) { arena_free(&a); return -1; }
    }
    if (strcmp(json_str(store, "fingerprint", ""), out_fp)) { json_obj_set(&a, store, "fingerprint", json_new_str(&a, out_fp)); dirty = true; }
    if (!json_get(store, "peers")) { json_obj_set(&a, store, "peers", json_new_obj(&a)); dirty = true; }
    if (dirty) {
        Buf out; buf_init(&out); json_write(&out, store); buf_push_c(&out, '\n');
        int rc = write_atomic(p.peer_tokens_file, out.data, out.len, 0600); buf_free(&out);
        if (rc) { arena_free(&a); return -1; }
    }
    arena_free(&a); return 0;
}

int peerd_print_cred(uint16_t port) {
    char tok[65], fp[65]; Buf cert, key; buf_init(&cert); buf_init(&key);
    int rc = peerd_ensure_creds(tok, fp, &cert, &key); buf_free(&cert); buf_free(&key);
    if (rc) { fprintf(stderr, "%s peerd-cred: credential error\n", BS_COMMAND); return 1; }
    printf("{\"token\":\"%s\",\"fingerprint\":\"%s\",\"version\":\"%s\",\"port\":%u}\n", tok, fp, BS_VERSION, (unsigned)(port ? port : BS_PEERD_DEFAULT_PORT));
    return 0;
}
