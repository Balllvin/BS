#include "bs.h"

#define BS_SANDBOX_MAX_OUTPUT (32U * 1024U)

extern char **environ;

/* ---------- Protected Paths Table ---------- */

static const char *const HIDDEN_HOME[42] = {
    ".ssh", ".gnupg", ".aws", ".config/gh", ".netrc", ".git-credentials",
    ".docker/config.json", ".kube", ".config/gcloud", ".azure", ".npmrc",
    ".pypirc", ".password-store", ".config/op", ".local/share/keyrings",
    ".dsh/.credentials.yaml", ".dsh/credentials.yaml", ".dsh/sessions",
    ".dsh/storages", ".dsh/.env", ".dsh/.env.disabled-by-bscode",
    ".mozilla", ".config/google-chrome", ".config/chromium",
    ".config/BraveSoftware", ".config/microsoft-edge", ".config/vivaldi",
    ".config/opera", "snap/firefox", "snap/chromium",
    ".var/app/org.mozilla.firefox", ".var/app/com.google.Chrome",
    ".var/app/org.chromium.Chromium", ".var/app/com.brave.Browser",
    "Library/Application Support/Google/Chrome",
    "Library/Application Support/Firefox",
    "Library/Application Support/BraveSoftware",
    "Library/Application Support/Microsoft Edge",
    "Library/Application Support/Chromium",
    "Library/Safari", "Library/Cookies", "Library/Keychains",
};

static const char *const BS_HOME_HIDDEN[13] = {
    "keys.json", "config.json", "logs", "session-titles.json",
    "session-index.json", "cache/session-index.json",
    "peer-sync-state.json", "peer-tokens.json", "peerd-key.pem",
    "sync-backups", "cache/v8", "kv-cache", "kv-cache-splash",
};

static const char *const BS_HARNESS_HIDDEN[7] = {
    ".credentials.yaml", "credentials.yaml", "sessions", "storages",
    "bs.patch.yml", ".env", ".env.disabled-by-bscode",
};

/* ---------- Shared Null-Terminated String Array Helper ---------- */

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} StrArr;

static void sa_push(StrArr *a, const char *s) {
    if (a->len + 1 >= a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 32;
        char **np = (char **)realloc(a->items, ncap * sizeof(char *));
        if (!np) abort();
        a->items = np;
        a->cap = ncap;
    }
    a->items[a->len++] = bs_strdup(s);
    a->items[a->len] = NULL;
}

static void sa_free(StrArr *a) {
    if (!a->items) return;
    for (size_t i = 0; i < a->len; i++) free(a->items[i]);
    free(a->items);
    a->items = NULL;
    a->len = 0;
    a->cap = 0;
}

static void sa_push_norm(StrArr *a, const char *p) {
    if (!p || !p[0]) return;
    char norm[PATH_MAX];
    normalize_lexical_path(p, norm, sizeof(norm));
    if (norm[0]) sa_push(a, norm);
}

static void sa_push_join(StrArr *a, const char *base, const char *rel) {
    if (!base || !base[0] || !rel || !rel[0]) return;
    char joined[PATH_MAX * 2];
    if (strcmp(base, "/") == 0) snprintf(joined, sizeof(joined), "/%s", rel);
    else snprintf(joined, sizeof(joined), "%s/%s", base, rel);
    sa_push_norm(a, joined);
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void sa_sort_dedup(StrArr *a) {
    if (a->len == 0) return;
    qsort(a->items, a->len, sizeof(char *), cmp_str_ptr);
    size_t w = 1;
    for (size_t r = 1; r < a->len; r++) {
        if (strcmp(a->items[r], a->items[w - 1]) != 0) a->items[w++] = a->items[r];
        else free(a->items[r]);
    }
    a->len = w;
    a->items[a->len] = NULL;
}

static bool is_dotenv_name(const char *name) {
    return strcmp(name, ".env") == 0 || strncmp(name, ".env.", 5) == 0;
}

static bool path_inside(const char *p, const char *dir) {
    if (!p || !dir || !dir[0]) return false;
    if (strcmp(dir, "/") == 0) return p[0] == '/';
    size_t dlen = strlen(dir);
    return strncmp(p, dir, dlen) == 0 && (p[dlen] == '\0' || p[dlen] == '/');
}

static void resolve_abs_norm(const char *p, char *out, size_t cap) {
    if (!p || !p[0]) { out[0] = '\0'; return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char cwdbuf[PATH_MAX];
    if (getcwd(cwdbuf, sizeof(cwdbuf))) {
        char joined[PATH_MAX * 2];
        snprintf(joined, sizeof(joined), "%s/%s", cwdbuf, p);
        normalize_lexical_path(joined, out, cap);
    } else {
        normalize_lexical_path(p, out, cap);
    }
}

static void resolve_real_or_norm(const char *p, char *out, size_t cap) {
    char rp[PATH_MAX];
    if (realpath(p, rp)) snprintf(out, cap, "%s", rp);
    else resolve_abs_norm(p, out, cap);
}

static void join_norm_pair(const char *base, const char *tail, char *out, size_t cap) {
    char joined[PATH_MAX * 2 + 2];
    if (!tail || !tail[0]) snprintf(joined, sizeof(joined), "%s", base);
    else if (strcmp(base, "/") == 0) snprintf(joined, sizeof(joined), "/%s", tail);
    else snprintf(joined, sizeof(joined), "%s/%s", base, tail);
    normalize_lexical_path(joined, out, cap);
}

static void resolve_canonical_path(const char *abs_norm, char *out, size_t cap) {
    if (!abs_norm || !abs_norm[0]) { if (cap) out[0] = '\0'; return; }
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", abs_norm);
    for (int hop = 0; hop < 8; hop++) {
        char rp[PATH_MAX];
        if (realpath(cur, rp)) { snprintf(out, cap, "%s", rp); return; }

        struct stat st;
        if (lstat(cur, &st) == 0 && S_ISLNK(st.st_mode)) {
            char target[PATH_MAX];
            ssize_t n = readlink(cur, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = '\0';
                if (target[0] == '/') {
                    normalize_lexical_path(target, cur, sizeof(cur));
                } else {
                    char dir[PATH_MAX];
                    snprintf(dir, sizeof(dir), "%s", cur);
                    char *sl = strrchr(dir, '/');
                    if (sl == dir) dir[1] = '\0';
                    else if (sl) *sl = '\0';
                    else snprintf(dir, sizeof(dir), "/");
                    join_norm_pair(dir, target, cur, sizeof(cur));
                }
                continue;
            }
        }

        char prefix[PATH_MAX];
        snprintf(prefix, sizeof(prefix), "%s", cur);
        bool followed_link = false;
        for (;;) {
            char *sl = strrchr(prefix, '/');
            if (!sl) break;
            size_t plen = (sl == prefix) ? 1 : (size_t)(sl - prefix);
            const char *tail = cur + plen;
            while (*tail == '/') tail++;
            if (sl == prefix) prefix[1] = '\0';
            else *sl = '\0';

            if (realpath(prefix, rp)) {
                join_norm_pair(rp, tail, out, cap);
                return;
            }
            if (lstat(prefix, &st) == 0 && S_ISLNK(st.st_mode)) {
                char target[PATH_MAX];
                ssize_t n = readlink(prefix, target, sizeof(target) - 1);
                if (n > 0) {
                    target[n] = '\0';
                    char resolved_link[PATH_MAX];
                    if (target[0] == '/') {
                        normalize_lexical_path(target, resolved_link, sizeof(resolved_link));
                    } else {
                        char parent[PATH_MAX];
                        snprintf(parent, sizeof(parent), "%s", prefix);
                        char *psl = strrchr(parent, '/');
                        if (psl == parent) parent[1] = '\0';
                        else if (psl) *psl = '\0';
                        else snprintf(parent, sizeof(parent), "/");
                        join_norm_pair(parent, target, resolved_link, sizeof(resolved_link));
                    }
                    join_norm_pair(resolved_link, tail, cur, sizeof(cur));
                    followed_link = true;
                    break;
                }
            }
            if (strcmp(prefix, "/") == 0) break;
        }
        if (!followed_link) break;
    }
    normalize_lexical_path(cur, out, cap);
}

static void scan_dotenv_dir(const char *dir, const char *proj_lex,
                            const char *proj_real, StrArr *sa) {
    if (!dir || !dir[0]) return;
    char d_real[PATH_MAX];
    resolve_real_or_norm(dir, d_real, sizeof(d_real));
    if (proj_lex[0] && (path_inside(dir, proj_lex) || path_inside(d_real, proj_lex))) return;
    if (proj_real[0] && (path_inside(dir, proj_real) || path_inside(d_real, proj_real))) return;

    sa_push_join(sa, dir, ".env");
    if (strcmp(d_real, dir) != 0) sa_push_join(sa, d_real, ".env");

    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (is_dotenv_name(ent->d_name)) sa_push_join(sa, dir, ent->d_name);
    }
    closedir(dp);
}

void hidden_paths_build(const char *cwd, HiddenPaths *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    BsPaths bp;
    bs_paths_get(&bp);
    const char *home = bp.home[0] ? bp.home : getenv("HOME");
    char home_norm[PATH_MAX] = { 0 }, home_real[PATH_MAX] = { 0 };
    if (home && home[0]) {
        resolve_abs_norm(home, home_norm, sizeof(home_norm));
        resolve_real_or_norm(home_norm, home_real, sizeof(home_real));
    }

    StrArr sa = { 0 };
    if (home_norm[0]) {
        for (size_t i = 0; i < sizeof(HIDDEN_HOME) / sizeof(HIDDEN_HOME[0]); i++) {
            sa_push_join(&sa, home_norm, HIDDEN_HOME[i]);
            if (strcmp(home_real, home_norm) != 0) sa_push_join(&sa, home_real, HIDDEN_HOME[i]);
        }
    }
    if (bp.bs_home[0]) {
        char bh_norm[PATH_MAX], bh_real[PATH_MAX];
        resolve_abs_norm(bp.bs_home, bh_norm, sizeof(bh_norm));
        resolve_canonical_path(bh_norm, bh_real, sizeof(bh_real));
        for (size_t i = 0; i < sizeof(BS_HOME_HIDDEN) / sizeof(BS_HOME_HIDDEN[0]); i++) {
            sa_push_join(&sa, bh_norm, BS_HOME_HIDDEN[i]);
            if (strcmp(bh_real, bh_norm) != 0) sa_push_join(&sa, bh_real, BS_HOME_HIDDEN[i]);
        }
        char harness_norm[PATH_MAX], harness_real[PATH_MAX];
        if (bp.harness_home[0]) resolve_abs_norm(bp.harness_home, harness_norm, sizeof(harness_norm));
        else join_norm_pair(bh_norm, "harness", harness_norm, sizeof(harness_norm));
        resolve_canonical_path(harness_norm, harness_real, sizeof(harness_real));
        for (size_t i = 0; i < sizeof(BS_HARNESS_HIDDEN) / sizeof(BS_HARNESS_HIDDEN[0]); i++) {
            sa_push_join(&sa, harness_norm, BS_HARNESS_HIDDEN[i]);
            if (strcmp(harness_real, harness_norm) != 0) sa_push_join(&sa, harness_real, BS_HARNESS_HIDDEN[i]);
        }
    }

    char proj_lex[PATH_MAX] = { 0 }, proj_real[PATH_MAX] = { 0 };
    if (cwd && cwd[0]) {
        resolve_abs_norm(cwd, proj_lex, sizeof(proj_lex));
        resolve_real_or_norm(proj_lex, proj_real, sizeof(proj_real));
    }
    if (home_norm[0]) scan_dotenv_dir(home_norm, proj_lex, proj_real, &sa);

    if (proj_lex[0]) {
        const char *bases[2] = { proj_lex, proj_real };
        int nb = (strcmp(proj_lex, proj_real) != 0) ? 2 : 1;
        for (int b = 0; b < nb; b++) {
            char cur[PATH_MAX];
            snprintf(cur, sizeof(cur), "%s", bases[b]);
            for (;;) {
                char *sl = strrchr(cur, '/');
                if (!sl) break;
                if (sl == cur) { if (cur[1] == '\0') break; cur[1] = '\0'; }
                else *sl = '\0';
                scan_dotenv_dir(cur, proj_lex, proj_real, &sa);
                if (strcmp(cur, "/") == 0) break;
            }
        }
    }

    sa_sort_dedup(&sa);
    out->paths = sa.items;
    out->n_paths = sa.len;
}

void hidden_paths_free(HiddenPaths *hp) {
    if (!hp) return;
    str_list_free(hp->paths, hp->n_paths);
    hp->paths = NULL;
    hp->n_paths = 0;
}

static bool hp_bsearch(const HiddenPaths *hp, const char *key) {
    if (!hp || !hp->paths || hp->n_paths == 0) return false;
    return bsearch(&key, hp->paths, hp->n_paths, sizeof(char *), cmp_str_ptr) != NULL;
}

static bool hidden_paths_match_one(const HiddenPaths *hp, const char *norm) {
    if (!norm || !norm[0]) return false;
    char probe[PATH_MAX];
    snprintf(probe, sizeof(probe), "%s", norm);
    for (size_t i = 1; probe[i]; i++) {
        if (probe[i] == '/') {
            probe[i] = '\0';
            if (hp_bsearch(hp, probe)) return true;
            probe[i] = '/';
        }
    }
    if (hp_bsearch(hp, probe)) return true;

    const char *sl = strrchr(norm, '/');
    const char *base = sl ? sl + 1 : norm;
    if (is_dotenv_name(base) && strcmp(base, ".env") != 0 && sl) {
        size_t dlen = (size_t)(sl - norm);
        if (dlen == 0) return hp_bsearch(hp, "/.env");
        if (dlen + 5 < sizeof(probe)) {
            memcpy(probe, norm, dlen);
            memcpy(probe + dlen, "/.env", 6);
            return hp_bsearch(hp, probe);
        }
    }
    return false;
}

bool hidden_paths_match(const HiddenPaths *hp, const char *path) {
    if (!hp || !hp->paths || hp->n_paths == 0 || !path || !path[0]) return false;
    char norm[PATH_MAX], canon[PATH_MAX];
    resolve_abs_norm(path, norm, sizeof(norm));
    if (hidden_paths_match_one(hp, norm)) return true;
    resolve_canonical_path(norm, canon, sizeof(canon));
    if (canon[0] && strcmp(canon, norm) != 0 && hidden_paths_match_one(hp, canon)) return true;
    return false;
}

/* ---------- Environment Sanitization ---------- */

static bool ascii_icontains(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               toupper((unsigned char)p[i]) == toupper((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool is_sensitive_env_name(const char *name) {
    if (!name) return false;
    return ascii_icontains(name, "KEY") ||
           ascii_icontains(name, "TOKEN") ||
           ascii_icontains(name, "SECRET");
}

char **build_sanitized_env(void) {
    StrArr sa = { 0 };
    if (environ) {
        for (size_t i = 0; environ[i]; i++) {
            const char *entry = environ[i];
            const char *eq = strchr(entry, '=');
            size_t klen = eq ? (size_t)(eq - entry) : strlen(entry);
            char *kbuf = (char *)malloc(klen + 1);
            if (!kbuf) abort();
            memcpy(kbuf, entry, klen);
            kbuf[klen] = '\0';
            bool sens = is_sensitive_env_name(kbuf);
            free(kbuf);
            if (!sens) sa_push(&sa, entry);
        }
    }
    if (!sa.items) {
        sa.items = (char **)calloc(1, sizeof(char *));
        if (!sa.items) abort();
    }
    return sa.items;
}

void free_env_list(char **envp) {
    if (!envp) return;
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
}

/* ---------- Sandbox Builders & Execution ---------- */

#if defined(__linux__)
static void build_bwrap_argv(const char *bwrap_bin, const char *cmd, const char *cwd,
                             SandboxPreset sandbox, bool allow_net,
                             const HiddenPaths *hp, StrArr *av) {
    sa_push(av, bwrap_bin);
    sa_push(av, "--ro-bind"); sa_push(av, "/"); sa_push(av, "/");
    sa_push(av, "--dev"); sa_push(av, "/dev");
    sa_push(av, "--proc"); sa_push(av, "/proc");
    sa_push(av, "--tmpfs"); sa_push(av, "/tmp");
    if (!allow_net) sa_push(av, "--unshare-net");

    char cwd_real[PATH_MAX];
    resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
    if (sandbox == SANDBOX_WORKSPACE_WRITE) {
        sa_push(av, "--bind"); sa_push(av, cwd_real); sa_push(av, cwd_real);
    }
    if (hp) {
        for (size_t i = 0; i < hp->n_paths; i++) {
            struct stat st;
            if (stat(hp->paths[i], &st) != 0) continue;
            char cp[PATH_MAX];
            resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
            if (S_ISDIR(st.st_mode)) { sa_push(av, "--tmpfs"); sa_push(av, cp); }
            else { sa_push(av, "--ro-bind"); sa_push(av, "/dev/null"); sa_push(av, cp); }
        }
    }
    sa_push(av, "--chdir"); sa_push(av, cwd_real);
    sa_push(av, "--"); sa_push(av, "/bin/sh"); sa_push(av, "-c"); sa_push(av, cmd);
}
#endif

#if defined(__APPLE__)
static void sb_append_quoted(Buf *b, const char *s) {
    buf_push_c(b, '"');
    for (; *s; s++) {
        if (*s == '\\' || *s == '"') { buf_push_c(b, '\\'); buf_push_c(b, *s); }
        else if (*s == '\n') buf_puts(b, "\\n");
        else if (*s == '\r') buf_puts(b, "\\r");
        else if (*s == '\t') buf_puts(b, "\\t");
        else buf_push_c(b, *s);
    }
    buf_push_c(b, '"');
}

static bool is_seatbelt_literal(const char *p) {
    const char *sl = strrchr(p, '/');
    if (is_dotenv_name(sl ? sl + 1 : p)) return true;
    size_t len = strlen(p);
    static const char *const exts[] = { ".json", ".yaml", ".pem", ".netrc", "credentials" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        size_t elen = strlen(exts[i]);
        if (len >= elen && strcmp(p + len - elen, exts[i]) == 0) return true;
    }
    struct stat st;
    return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void build_seatbelt_profile(const char *cwd, SandboxPreset sandbox,
                                   bool allow_net, const HiddenPaths *hp, Buf *out) {
    buf_init(out);
    buf_puts(out, "(version 1) (allow default) (deny file-write*)");
    if (sandbox == SANDBOX_WORKSPACE_WRITE) {
        char cwd_real[PATH_MAX];
        resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
        buf_puts(out, " (allow file-write* (subpath ");
        sb_append_quoted(out, cwd_real);
        buf_puts(out, ") (subpath \"/tmp\") (subpath \"/private/tmp\") "
                      "(subpath \"/var/folders\") (subpath \"/private/var/folders\"))");
    }
    if (!allow_net) buf_puts(out, " (deny network*)");
    if (hp) {
        for (size_t i = 0; i < hp->n_paths; i++) {
            char cp[PATH_MAX];
            resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
            buf_printf(out, " (deny file-read* file-write* (%s ",
                       is_seatbelt_literal(hp->paths[i]) ? "literal" : "subpath");
            sb_append_quoted(out, cp);
            buf_puts(out, "))");
        }
    }
}
#endif

int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox,
                      bool allow_net, const HiddenPaths *hp,
                      int timeout_ms, volatile sig_atomic_t *cancel_flag,
                      Buf *out, int *out_exit) {
    if (out_exit) *out_exit = -1;
    if (!cmd || !out) return -1;
    buf_clear(out);

    const char *work_cwd = (cwd && cwd[0]) ? cwd : ".";
    StrArr av = { 0 };
    const char *prog = NULL;

    if (sandbox == SANDBOX_DANGER_FULL_ACCESS) {
        prog = "/bin/sh";
        sa_push(&av, prog); sa_push(&av, "-c"); sa_push(&av, cmd);
    } else {
#if defined(__linux__)
        char bwrap_bin[PATH_MAX];
        if (!find_in_path("bwrap", bwrap_bin, sizeof(bwrap_bin))) {
            buf_puts(out, "bubblewrap (bwrap) not found in PATH; "
                          "install bubblewrap or use always-approve\n");
            return -1;
        }
        build_bwrap_argv(bwrap_bin, cmd, work_cwd, sandbox, allow_net, hp, &av);
        prog = av.items[0];
#elif defined(__APPLE__)
        Buf profile;
        build_seatbelt_profile(work_cwd, sandbox, allow_net, hp, &profile);
        prog = "/usr/bin/sandbox-exec";
        sa_push(&av, prog); sa_push(&av, "-p");
        sa_push(&av, profile.data ? profile.data : "(version 1) (allow default)");
        sa_push(&av, "/bin/sh"); sa_push(&av, "-c"); sa_push(&av, cmd);
        buf_free(&profile);
#else
        (void)allow_net; (void)hp;
        buf_puts(out, "sandboxing is only supported on Linux (bwrap) and macOS (sandbox-exec)\n");
        return -1;
#endif
    }

    int pfd[2];
    if (pipe(pfd) != 0) {
        buf_printf(out, "pipe failed: %s\n", strerror(errno));
        sa_free(&av);
        return -1;
    }
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) {
        buf_printf(out, "fork failed: %s\n", strerror(errno));
        close(pfd[0]); close(pfd[1]);
        free_env_list(envp); sa_free(&av);
        return -1;
    }
    if (pid == 0) {
        setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            if (devnull > STDERR_FILENO) close(devnull);
        }
        dup2(pfd[1], STDOUT_FILENO);
        dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        signal(SIGPIPE, SIG_DFL);
        if (chdir(work_cwd) != 0) _exit(127);
        execve(prog, av.items, envp);
        _exit(127);
    }

    setpgid(pid, pid);
    close(pfd[1]);
    free_env_list(envp);
    sa_free(&av);

    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    size_t total_bytes = 0;
    bool truncated = false, timed_out = false, cancelled = false, eof = false;
    uint64_t deadline = (timeout_ms > 0) ? (now_ms() + (uint64_t)timeout_ms) : 0;

    while (!eof) {
        if (cancel_flag && *cancel_flag) { cancelled = true; kill(-pid, SIGKILL); break; }
        int poll_ms = cancel_flag ? 100 : -1;
        if (deadline > 0) {
            uint64_t cur = now_ms();
            if (cur >= deadline) { timed_out = true; kill(-pid, SIGKILL); break; }
            uint64_t rem = deadline - cur;
            int rem_ms = (rem > (uint64_t)INT_MAX) ? INT_MAX : (int)rem;
            if (poll_ms < 0 || rem_ms < poll_ms) poll_ms = rem_ms;
        }
        struct pollfd fds[1] = { { .fd = pfd[0], .events = POLLIN, .revents = 0 } };
        int pr = poll(fds, 1, poll_ms);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            for (;;) {
                char tmp[4096];
                ssize_t nr = read(pfd[0], tmp, sizeof(tmp));
                if (nr > 0) {
                    if (out->len < BS_SANDBOX_MAX_OUTPUT) {
                        size_t room = BS_SANDBOX_MAX_OUTPUT - out->len;
                        size_t take = ((size_t)nr < room) ? (size_t)nr : room;
                        buf_push(out, tmp, take);
                        if ((size_t)nr > room) truncated = true;
                    } else {
                        truncated = true;
                    }
                    total_bytes += (size_t)nr;
                } else if (nr == 0) {
                    eof = true; break;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    eof = true; break;
                }
            }
        }
    }
    close(pfd[0]);

    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}

    if (truncated) buf_printf(out, "\n...[output truncated: kept first 32 KB of %zu bytes]\n", total_bytes);
    if (cancelled) { buf_puts(out, "\n[command cancelled]\n"); if (out_exit) *out_exit = 130; return 0; }
    if (timed_out) { buf_puts(out, "\n[command timed out]\n"); if (out_exit) *out_exit = 124; return 0; }
    if (out_exit) {
        if (WIFEXITED(status)) *out_exit = WEXITSTATUS(status);
        else if (WIFSIGNALED(status)) *out_exit = 128 + WTERMSIG(status);
        else *out_exit = -1;
    }
    return 0;
}
