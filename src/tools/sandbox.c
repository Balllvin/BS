#include "bs_agent.h"

extern char **environ;

static const char *const HIDDEN_HOME[42] = {
    ".ssh", ".gnupg", ".aws", ".config/gh", ".netrc", ".git-credentials", ".docker/config.json", ".kube", ".config/gcloud", ".azure", ".npmrc", ".pypirc",
    ".password-store", ".config/op", ".local/share/keyrings", ".dsh/.credentials.yaml", ".dsh/credentials.yaml", ".dsh/sessions", ".dsh/storages", ".dsh/.env",
    ".dsh/.env.disabled-by-bscode", ".mozilla", ".config/google-chrome", ".config/chromium", ".config/BraveSoftware", ".config/microsoft-edge", ".config/vivaldi",
    ".config/opera", "snap/firefox", "snap/chromium", ".var/app/org.mozilla.firefox", ".var/app/com.google.Chrome", ".var/app/org.chromium.Chromium",
    ".var/app/com.brave.Browser", "Library/Application Support/Google/Chrome", "Library/Application Support/Firefox", "Library/Application Support/BraveSoftware",
    "Library/Application Support/Microsoft Edge", "Library/Application Support/Chromium", "Library/Safari", "Library/Cookies", "Library/Keychains",
};

static const char *const BS_HOME_HIDDEN[16] = {
    "keys.json", "config.json", "logs", "sessions", "harness", "harnesses", "session-titles.json", "session-index.json", "cache/session-index.json",
    "peer-sync-state.json", "peer-tokens.json", "peerd-key.pem", "sync-backups", "cache/v8", "kv-cache", "kv-cache-splash",
};

typedef struct { char **items; size_t len, cap; } SbStrArr;

static void sa_push(SbStrArr *a, const char *s) {
    if (a->len + 1 >= a->cap) {
        a->cap = a->cap ? a->cap * 2 : 32;
        if (!(a->items = (char **)realloc(a->items, a->cap * sizeof(char *)))) abort();
    }
    a->items[a->len++] = bs_strdup(s); a->items[a->len] = NULL;
}

static void sa_free(SbStrArr *a) { bs_free_env(a->items); a->items = NULL; a->len = a->cap = 0; }

static void join_norm_pair(const char *base, const char *tail, char *out, size_t cap) {
    char joined[PATH_MAX * 2 + 2];
    if (!tail || !tail[0]) snprintf(joined, sizeof(joined), "%s", base);
    else if (!strcmp(base, "/")) snprintf(joined, sizeof(joined), "/%s", tail);
    else snprintf(joined, sizeof(joined), "%s/%s", base, tail);
    normalize_lexical_path(joined, out, cap);
}

static void sa_push_join(SbStrArr *a, const char *base, const char *rel) {
    if (!base || !base[0] || !rel || !rel[0]) return;
    char norm[PATH_MAX]; join_norm_pair(base, rel, norm, sizeof(norm)); if (norm[0]) sa_push(a, norm);
}

static int cmp_str_ptr(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

static void sa_sort_dedup(SbStrArr *a) {
    if (a->len == 0) return;
    qsort(a->items, a->len, sizeof(char *), cmp_str_ptr);
    size_t w = 1;
    for (size_t r = 1; r < a->len; r++) { if (strcmp(a->items[r], a->items[w - 1])) a->items[w++] = a->items[r]; else free(a->items[r]); }
    a->len = w; a->items[a->len] = NULL;
}

static bool is_dotenv_name(const char *name) { return !strcmp(name, ".env") || !strncmp(name, ".env.", 5); }

static bool path_inside(const char *p, const char *dir) {
    if (!p || !dir || !dir[0]) return false;
    if (!strcmp(dir, "/")) return p[0] == '/';
    size_t dlen = strlen(dir);
    return !strncmp(p, dir, dlen) && (p[dlen] == '\0' || p[dlen] == '/');
}

static void resolve_abs_norm(const char *p, char *out, size_t cap) {
    if (!p || !p[0]) { if (cap) out[0] = '\0'; return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char cwdbuf[PATH_MAX];
    if (getcwd(cwdbuf, sizeof(cwdbuf))) join_norm_pair(cwdbuf, p, out, cap); else normalize_lexical_path(p, out, cap);
}

static void resolve_real_or_norm(const char *p, char *out, size_t cap) {
    char rp[PATH_MAX]; if (realpath(p, rp)) snprintf(out, cap, "%s", rp); else resolve_abs_norm(p, out, cap);
}

static bool read_link_resolved(const char *link_path, const char *tail, char *out, size_t cap) {
    struct stat st; char target[PATH_MAX], base[PATH_MAX];
    if (lstat(link_path, &st) != 0 || !S_ISLNK(st.st_mode)) return false;
    ssize_t n = readlink(link_path, target, sizeof(target) - 1); if (n <= 0) return false;
    target[n] = '\0';
    if (target[0] == '/') normalize_lexical_path(target, base, sizeof(base));
    else {
        char dir[PATH_MAX]; snprintf(dir, sizeof(dir), "%s", link_path); char *sl = strrchr(dir, '/');
        if (sl == dir) dir[1] = '\0'; else if (sl) *sl = '\0'; else snprintf(dir, sizeof(dir), "/");
        join_norm_pair(dir, target, base, sizeof(base));
    }
    join_norm_pair(base, tail, out, cap); return true;
}

static void resolve_canonical_path(const char *abs_norm, char *out, size_t cap) {
    if (!abs_norm || !abs_norm[0]) { if (cap) out[0] = '\0'; return; }
    char cur[PATH_MAX]; snprintf(cur, sizeof(cur), "%s", abs_norm);
    for (int hop = 0; hop < 8; hop++) {
        char rp[PATH_MAX], next[PATH_MAX];
        if (realpath(cur, rp)) { snprintf(out, cap, "%s", rp); return; }
        if (read_link_resolved(cur, NULL, next, sizeof(next))) { snprintf(cur, sizeof(cur), "%s", next); continue; }
        char prefix[PATH_MAX]; snprintf(prefix, sizeof(prefix), "%s", cur);
        bool followed_link = false;
        for (;;) {
            char *sl = strrchr(prefix, '/');
            if (!sl) break;
            size_t plen = (sl == prefix) ? 1 : (size_t)(sl - prefix);
            const char *tail = cur + plen;
            while (*tail == '/') tail++;
            if (sl == prefix) prefix[1] = '\0'; else *sl = '\0';
            if (realpath(prefix, rp)) { join_norm_pair(rp, tail, out, cap); return; }
            if (read_link_resolved(prefix, tail, next, sizeof(next))) { snprintf(cur, sizeof(cur), "%s", next); followed_link = true; break; }
            if (!strcmp(prefix, "/")) break;
        }
        if (!followed_link) break;
    }
    normalize_lexical_path(cur, out, cap);
}

static void scan_dotenv_dir(const char *dir, const char *proj_lex, const char *proj_real, SbStrArr *sa) {
    if (!dir || !dir[0]) return;
    char d_real[PATH_MAX]; resolve_real_or_norm(dir, d_real, sizeof(d_real));
    if (proj_lex[0] && (path_inside(dir, proj_lex) || path_inside(d_real, proj_lex))) return;
    if (proj_real[0] && (path_inside(dir, proj_real) || path_inside(d_real, proj_real))) return;
    sa_push_join(sa, dir, ".env"); if (strcmp(d_real, dir) != 0) sa_push_join(sa, d_real, ".env");
    DIR *dp = opendir(dir); if (!dp) return;
    for (struct dirent *ent; (ent = readdir(dp)) != NULL;) if (is_dotenv_name(ent->d_name)) sa_push_join(sa, dir, ent->d_name);
    closedir(dp);
}

static void push_hidden_list(SbStrArr *sa, const char *base, const char *canon, const char *const *list, size_t n) {
    for (size_t i = 0; i < n; i++) {
        sa_push_join(sa, base, list[i]);
        if (strcmp(canon, base) != 0) sa_push_join(sa, canon, list[i]);
    }
}

void hidden_paths_build(const char *cwd, HiddenPaths *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    BsPaths bp; bs_paths_get(&bp);
    const char *home = bp.home[0] ? bp.home : getenv("HOME");
    char home_norm[PATH_MAX] = { 0 }, home_real[PATH_MAX] = { 0 }, proj_lex[PATH_MAX] = { 0 }, proj_real[PATH_MAX] = { 0 };
    if (home && home[0]) { resolve_abs_norm(home, home_norm, sizeof(home_norm)); resolve_real_or_norm(home_norm, home_real, sizeof(home_real)); }
    SbStrArr sa = { 0 };
    if (home_norm[0]) push_hidden_list(&sa, home_norm, home_real, HIDDEN_HOME, sizeof(HIDDEN_HOME) / sizeof(HIDDEN_HOME[0]));
    if (bp.bs_home[0]) {
        char bh_norm[PATH_MAX], bh_real[PATH_MAX];
        resolve_abs_norm(bp.bs_home, bh_norm, sizeof(bh_norm)); resolve_canonical_path(bh_norm, bh_real, sizeof(bh_real));
        push_hidden_list(&sa, bh_norm, bh_real, BS_HOME_HIDDEN, sizeof(BS_HOME_HIDDEN) / sizeof(BS_HOME_HIDDEN[0]));
    }
    if (cwd && cwd[0]) { resolve_abs_norm(cwd, proj_lex, sizeof(proj_lex)); resolve_real_or_norm(proj_lex, proj_real, sizeof(proj_real)); }
    if (home_norm[0]) scan_dotenv_dir(home_norm, proj_lex, proj_real, &sa);
    if (proj_lex[0]) {
        const char *bases[2] = { proj_lex, proj_real };
        for (int b = 0, nb = strcmp(proj_lex, proj_real) ? 2 : 1; b < nb; b++) {
            char cur[PATH_MAX]; snprintf(cur, sizeof(cur), "%s", bases[b]);
            for (;;) {
                char *sl = strrchr(cur, '/'); if (!sl) break;
                if (sl == cur) { if (cur[1] == '\0') break; cur[1] = '\0'; } else *sl = '\0';
                scan_dotenv_dir(cur, proj_lex, proj_real, &sa);
                if (!strcmp(cur, "/")) break;
            }
        }
    }
    sa_sort_dedup(&sa); out->paths = sa.items; out->n_paths = sa.len;
}

void hidden_paths_free(HiddenPaths *hp) { if (hp) { str_list_free(hp->paths, hp->n_paths); hp->paths = NULL; hp->n_paths = 0; } }

static bool hp_bsearch(const HiddenPaths *hp, const char *key) {
    return hp && hp->paths && hp->n_paths && bsearch(&key, hp->paths, hp->n_paths, sizeof(char *), cmp_str_ptr) != NULL;
}

static bool hidden_paths_match_one(const HiddenPaths *hp, const char *norm) {
    if (!norm || !norm[0]) return false;
    char probe[PATH_MAX]; snprintf(probe, sizeof(probe), "%s", norm);
    for (size_t i = 1; probe[i]; i++) if (probe[i] == '/') { probe[i] = '\0'; if (hp_bsearch(hp, probe)) return true; probe[i] = '/'; }
    if (hp_bsearch(hp, probe)) return true;
    const char *sl = strrchr(norm, '/'), *base = sl ? sl + 1 : norm;
    if (is_dotenv_name(base) && strcmp(base, ".env") != 0 && sl) {
        size_t dlen = (size_t)(sl - norm);
        if (dlen == 0) return hp_bsearch(hp, "/.env");
        if (dlen + 5 < sizeof(probe)) { memcpy(probe, norm, dlen); memcpy(probe + dlen, "/.env", 6); return hp_bsearch(hp, probe); }
    }
    return false;
}

bool hidden_paths_match(const HiddenPaths *hp, const char *path) {
    if (!hp || !hp->paths || hp->n_paths == 0 || !path || !path[0]) return false;
    char norm[PATH_MAX], canon[PATH_MAX];
    resolve_abs_norm(path, norm, sizeof(norm));
    if (hidden_paths_match_one(hp, norm)) return true;
    resolve_canonical_path(norm, canon, sizeof(canon));
    return canon[0] && strcmp(canon, norm) != 0 && hidden_paths_match_one(hp, canon);
}

static bool is_sensitive_key_n(const char *k, size_t n) {
    if (n == 10 && !strncasecmp(k, "XAUTHORITY", 10)) return false;
    static const char *const SENS[] = { "KEY", "TOKEN", "SECRET", "PASSWORD", "PASSWD", "CREDENTIAL", "AUTH", "COOKIE", "DATABASE_URL", "REDIS_URL", NULL };
    for (size_t i = 0; SENS[i]; i++) if (bs_fast_memmem_ci(k, n, SENS[i], strlen(SENS[i]))) return true;
    return false;
}

bool is_sensitive_env_name(const char *name) { return name && is_sensitive_key_n(name, strlen(name)); }

char **build_sanitized_env(void) {
    SbStrArr sa = { 0 };
    if (environ) {
        for (size_t i = 0; environ[i]; i++) {
            const char *eq = strchr(environ[i], '=');
            size_t klen = eq ? (size_t)(eq - environ[i]) : strlen(environ[i]);
            if (!is_sensitive_key_n(environ[i], klen)) sa_push(&sa, environ[i]);
        }
    }
    if (!sa.items) { sa.items = (char **)calloc(1, sizeof(char *)); if (!sa.items) abort(); }
    return sa.items;
}

void free_env_list(char **envp) { bs_free_env(envp); }

void bs_kill_pid(pid_t pid, bool process_group) {
    if (pid <= 1) return;
    pid_t target = process_group ? -pid : pid;
    if (kill(target, SIGTERM) == 0) {
        for (int i = 0; i < 10; i++) {
            int st = 0; pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) return;
            bs_sleep_ms(20);
        }
        (void)kill(target, SIGKILL);
    }
    int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

void bs_free_env(char **envp) { if (!envp) return; for (size_t i = 0; envp[i]; i++) free(envp[i]); free(envp); }

char **bs_build_env_ov(const BsEnvOverride *ov, size_t n_ov) {
    size_t base_cnt = 0; if (environ) while (environ[base_cnt]) base_cnt++;
    char **out = (char **)calloc(base_cnt + n_ov + 1, sizeof(char *));
    if (!out) return NULL;
    size_t idx = 0;
    for (size_t i = 0; i < base_cnt; i++) {
        const char *eq = strchr(environ[i], '='); if (!eq) continue;
        size_t klen = (size_t)(eq - environ[i]); bool skip = false;
        for (size_t j = 0; j < n_ov && !skip; j++) skip = (strlen(ov[j].key) == klen && !strncmp(environ[i], ov[j].key, klen));
        if (!skip) out[idx++] = bs_strdup(environ[i]);
    }
    for (size_t j = 0; j < n_ov; j++) {
        if (!ov[j].val) continue;
        size_t need = strlen(ov[j].key) + strlen(ov[j].val) + 2;
        char *entry = (char *)malloc(need);
        if (!entry) { bs_free_env(out); return NULL; }
        snprintf(entry, need, "%s=%s", ov[j].key, ov[j].val); out[idx++] = entry;
    }
    out[idx] = NULL; return out;
}

typedef struct {
    char *const *argv, *const *envp; const char *cwd, *bg_cmd;
    int timeout_ms; size_t max_out, bg_id_cap; bool use_execvp, report_err;
    volatile sig_atomic_t *cancel_flag, *bg_flag; BgJobTable *bg_jobs; char *out_bg_id;
} ProcOpts;

static int run_proc_core(const ProcOpts *o, Buf *out, int *out_exit,
                         bool *out_timed_out, bool *out_cancelled, bool *out_trunc, size_t *out_total) {
    if (out_exit) *out_exit = -1;
    if (out) buf_clear(out);
    char resolved[PATH_MAX];
    const char *exec_path = o->argv[0];
    if (!o->use_execvp && o->envp && strchr(o->argv[0], '/') == NULL) {
        if (!find_in_path(o->argv[0], resolved, sizeof(resolved))) { errno = ENOENT; return -1; }
        exec_path = resolved;
    }
    int pfd[2];
    if (pipe(pfd) != 0) { int e = errno; if (o->report_err && out) buf_printf(out, "pipe failed: %s\n", strerror(e)); errno = e; return -1; }
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC); (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno; if (o->report_err && out) buf_printf(out, "fork failed: %s\n", strerror(e));
        close(pfd[0]); close(pfd[1]); errno = e; return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { (void)dup2(dn, STDIN_FILENO); if (dn > STDERR_FILENO) close(dn); }
        (void)dup2(pfd[1], STDOUT_FILENO); (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]); signal(SIGPIPE, SIG_DFL);
        if (o->cwd && o->cwd[0] && chdir(o->cwd) != 0) _exit(127);
        if (o->use_execvp) execvp(exec_path, o->argv); else execve(exec_path, o->argv, o->envp);
        _exit(127);
    }
    (void)setpgid(pid, pid); close(pfd[1]);
    int fl = fcntl(pfd[0], F_GETFL, 0); if (fl >= 0) (void)fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
    size_t cap_out = o->max_out ? o->max_out : (4U * 1024U * 1024U);
    uint64_t deadline = (o->timeout_ms > 0) ? (now_mono_ms() + (uint64_t)o->timeout_ms) : 0;
    bool eof = false;
    while (!eof) {
        bool want_cancel = (o->cancel_flag && __atomic_load_n(o->cancel_flag, __ATOMIC_ACQUIRE));
        if (o->bg_flag && __atomic_load_n(o->bg_flag, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(o->bg_flag, 0, __ATOMIC_RELEASE);
            if (o->bg_jobs && bg_adopt_running_child(o->bg_jobs, pid, pid, pfd[0], o->bg_cmd,
                    out ? out->data : NULL, out ? out->len : 0, o->out_bg_id, o->bg_id_cap) == 0) return 1;
        }
        if (want_cancel) { *out_cancelled = true; kill(-pid, SIGKILL); break; }
        int poll_ms = (o->cancel_flag || o->bg_flag) ? BG_POLL_STEP_MS : -1;
        if (deadline > 0) {
            uint64_t cur = now_mono_ms(); if (cur >= deadline) { *out_timed_out = true; kill(-pid, SIGKILL); break; }
            uint64_t rem = deadline - cur; int rem_ms = (rem > (uint64_t)INT_MAX) ? INT_MAX : (int)rem;
            if (poll_ms < 0 || rem_ms < poll_ms) poll_ms = rem_ms;
        }
        struct pollfd fds[1] = { { .fd = pfd[0], .events = POLLIN, .revents = 0 } };
        int pr = poll(fds, 1, poll_ms);
        if (pr < 0) { if (errno == EINTR) continue; if (o->report_err && out) buf_printf(out, "\n[poll failed: %s]\n", strerror(errno)); kill(-pid, SIGKILL); break; }
        if (pr > 0 && (fds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            for (;;) {
                char tmp[4096]; ssize_t nr = read(pfd[0], tmp, sizeof(tmp));
                if (nr > 0) {
                    if (out && out->len < cap_out) {
                        size_t room = cap_out - out->len, take = ((size_t)nr < room) ? (size_t)nr : room;
                        buf_push(out, tmp, take); if ((size_t)nr > room) *out_trunc = true;
                    } else if (out) *out_trunc = true;
                    *out_total += (size_t)nr;
                } else if (nr == 0 || (nr < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { eof = true; break; }
                else if (errno != EINTR) break;
            }
        }
    }
    close(pfd[0]);
    int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (out_exit) *out_exit = WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1;
    return 0;
}

int bs_run_argv(char *const argv[], char *const envp[], const char *cwd,
                int timeout_ms, size_t max_out, Buf *out_combined, int *out_exit) {
    if (out_exit) *out_exit = -1;
    if (out_combined) buf_clear(out_combined);
    if (!argv || !argv[0]) return -1;
    bool timed_out = false, cancelled = false, trunc = false; size_t total = 0;
    ProcOpts o = { .argv = argv, .envp = envp, .cwd = cwd, .timeout_ms = timeout_ms, .max_out = max_out, .use_execvp = !envp };
    if (run_proc_core(&o, out_combined, out_exit, &timed_out, &cancelled, &trunc, &total) != 0) return -1;
    if (timed_out) { if (out_exit) *out_exit = -1; errno = ETIMEDOUT; return -1; }
    return 0;
}

#if defined(__linux__) || defined(__APPLE__)
static bool read_git_ptr_file(const char *path, char *buf, size_t cap) {
    struct stat st; if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) return false;
    FILE *fp = fopen(path, "rb"); if (!fp) return false;
    size_t n = fread(buf, 1, cap - 1, fp); fclose(fp); buf[n] = '\0';
    char *nl = strpbrk(buf, "\r\n"); if (nl) *nl = '\0';
    trim_ascii(buf); return buf[0] != '\0';
}

static bool git_child_is(const char *dir, const char *name, bool want_dir) {
    char p[PATH_MAX]; struct stat st;
    return bs_path_join2(p, sizeof(p), dir, name) && stat(p, &st) == 0 && (want_dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
}
static bool is_valid_git_meta(const char *dir, const char *cwd_real, const HiddenPaths *hp, const char *dotgit, bool common) {
    struct stat st;
    if (dir[0] != '/' || !strcmp(dir, "/") || stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) return false;
    if (path_inside(cwd_real, dir) || (hp && hidden_paths_match(hp, dir)) || !git_child_is(dir, "HEAD", false)) return false;
    if (!common && dotgit) {
        char bp[PATH_MAX], bline[PATH_MAX + 16], breal[PATH_MAX];
        if (bs_path_join2(bp, sizeof(bp), dir, "gitdir") && read_git_ptr_file(bp, bline, sizeof(bline)) && realpath(bline, breal) && !strcmp(breal, dotgit)) return true;
    }
    size_t dl = strlen(dir);
    bool git_named = strstr(dir, "/.git/") != NULL || (dl >= 5 && !strcmp(dir + dl - 5, "/.git")) || (common && dl >= 4 && !strcmp(dir + dl - 4, ".git"));
    return git_named && git_child_is(dir, "objects", true) && git_child_is(dir, "refs", true) && git_child_is(dir, "config", false);
}
static void resolve_linked_git_dirs(const char *cwd_real, const HiddenPaths *hp, char gitdir[PATH_MAX], char commondir[PATH_MAX]) {
    gitdir[0] = '\0'; commondir[0] = '\0';
    char dotgit[PATH_MAX], line[PATH_MAX + 16], joined[PATH_MAX + 16], cdfile[PATH_MAX];
    if (!bs_path_join2(dotgit, sizeof(dotgit), cwd_real, ".git") || !read_git_ptr_file(dotgit, line, sizeof(line)) || strncmp(line, "gitdir:", 7) != 0) return;
    char *p = line + 7; trim_ascii(p); if (!p[0]) return;
    if (p[0] == '/') snprintf(joined, sizeof(joined), "%s", p); else join_norm_pair(cwd_real, p, joined, sizeof(joined));
    if (!realpath(joined, gitdir) || !is_valid_git_meta(gitdir, cwd_real, hp, dotgit, false)) { gitdir[0] = '\0'; return; }
    if (bs_path_join2(cdfile, sizeof(cdfile), gitdir, "commondir") && read_git_ptr_file(cdfile, line, sizeof(line))) {
        if (line[0] == '/') snprintf(joined, sizeof(joined), "%s", line); else join_norm_pair(gitdir, line, joined, sizeof(joined));
        if (!realpath(joined, commondir) || !strcmp(commondir, gitdir) || !is_valid_git_meta(commondir, cwd_real, hp, NULL, true)) commondir[0] = '\0';
    }
}
#endif

#if defined(__linux__)
static void build_bwrap_argv(const char *bwrap_bin, char *const inner_argv[], const char *cwd,
                             SandboxPreset sandbox, bool allow_net, const HiddenPaths *hp, SbStrArr *av) {
    sa_push(av, bwrap_bin); sa_push(av, "--ro-bind"); sa_push(av, "/"); sa_push(av, "/"); sa_push(av, "--dev"); sa_push(av, "/dev"); sa_push(av, "--proc"); sa_push(av, "/proc"); sa_push(av, "--tmpfs"); sa_push(av, "/tmp");
    if (!allow_net) sa_push(av, "--unshare-net");
    char cwd_real[PATH_MAX]; resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
    struct stat cst;
    if (sandbox == SANDBOX_WORKSPACE_WRITE) {
        sa_push(av, "--bind"); sa_push(av, cwd_real); sa_push(av, cwd_real);
        char gitdir[PATH_MAX], commondir[PATH_MAX]; resolve_linked_git_dirs(cwd_real, hp, gitdir, commondir);
        if (gitdir[0]) { sa_push(av, "--bind"); sa_push(av, gitdir); sa_push(av, gitdir); }
        if (commondir[0]) { sa_push(av, "--bind"); sa_push(av, commondir); sa_push(av, commondir); }
    } else if (path_inside(cwd_real, "/tmp") && strcmp(cwd_real, "/tmp") && !stat(cwd_real, &cst) && S_ISDIR(cst.st_mode) && (!hp || !hidden_paths_match(hp, cwd_real))) {
        sa_push(av, "--ro-bind"); sa_push(av, cwd_real); sa_push(av, cwd_real);
    }
    for (size_t i = 0; hp && i < hp->n_paths; i++) {
        struct stat st; if (stat(hp->paths[i], &st) != 0) continue;
        char cp[PATH_MAX]; resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
        if (S_ISDIR(st.st_mode)) { sa_push(av, "--tmpfs"); sa_push(av, cp); }
        else { sa_push(av, "--ro-bind"); sa_push(av, "/dev/null"); sa_push(av, cp); }
    }
    sa_push(av, "--chdir"); sa_push(av, cwd_real);
    sa_push(av, "--"); for (size_t i = 0; inner_argv[i]; i++) sa_push(av, inner_argv[i]);
}
#endif

#if defined(__APPLE__)
static void sb_append_quoted(Buf *b, const char *s) {
    buf_push_c(b, '"');
    for (; *s; s++) {
        if (*s == '\\' || *s == '"') { buf_push_c(b, '\\'); buf_push_c(b, *s); }
        else if (*s == '\n') buf_puts(b, "\\n"); else if (*s == '\r') buf_puts(b, "\\r");
        else if (*s == '\t') buf_puts(b, "\\t"); else buf_push_c(b, *s);
    }
    buf_push_c(b, '"');
}

static bool is_seatbelt_literal(const char *p) {
    const char *sl = strrchr(p, '/'); if (is_dotenv_name(sl ? sl + 1 : p)) return true;
    size_t len = strlen(p); static const char *const exts[] = { ".json", ".yaml", ".pem", ".netrc", "credentials" };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) if (len >= strlen(exts[i]) && !strcmp(p + len - strlen(exts[i]), exts[i])) return true;
    struct stat st; return stat(p, &st) == 0 && S_ISREG(st.st_mode);
}

static void build_seatbelt_profile(const char *cwd, SandboxPreset sandbox, bool allow_net, const HiddenPaths *hp, Buf *out) {
    buf_init(out); buf_puts(out, "(version 1) (allow default) (deny file-write*)");
    if (sandbox == SANDBOX_WORKSPACE_WRITE) {
        char cwd_real[PATH_MAX], gitdir[PATH_MAX], commondir[PATH_MAX];
        resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
        resolve_linked_git_dirs(cwd_real, hp, gitdir, commondir);
        buf_puts(out, " (allow file-write* (subpath "); sb_append_quoted(out, cwd_real);
        buf_puts(out, ") (subpath \"/tmp\") (subpath \"/private/tmp\") (subpath \"/var/folders\") (subpath \"/private/var/folders\"))");
        if (gitdir[0]) { buf_puts(out, " (allow file-write* (subpath "); sb_append_quoted(out, gitdir); buf_puts(out, "))"); }
        if (commondir[0]) { buf_puts(out, " (allow file-write* (subpath "); sb_append_quoted(out, commondir); buf_puts(out, "))"); }
    }
    if (!allow_net) buf_puts(out, " (deny network*)");
    for (size_t i = 0; hp && i < hp->n_paths; i++) {
        char cp[PATH_MAX]; resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
        buf_printf(out, " (deny file-read* file-write* (%s ", is_seatbelt_literal(hp->paths[i]) ? "literal" : "subpath");
        sb_append_quoted(out, cp); buf_puts(out, "))");
    }
}
#endif

int bs_sandbox_wrap_argv(char *const inner_argv[], const char *work_cwd, SandboxPreset sandbox,
                         bool allow_net, const HiddenPaths *hp, char ***out_argv, Buf *out) {
    if (!inner_argv || !inner_argv[0] || !out_argv) return -1;
    *out_argv = NULL; SbStrArr av = { 0 }; const char *wc = (work_cwd && work_cwd[0]) ? work_cwd : ".";
    if (sandbox == SANDBOX_DANGER_FULL_ACCESS) {
        for (size_t i = 0; inner_argv[i]; i++) sa_push(&av, inner_argv[i]);
        *out_argv = av.items; return 0;
    }
#if defined(__linux__)
    char bwrap_bin[PATH_MAX];
    if (!find_in_path("bwrap", bwrap_bin, sizeof(bwrap_bin))) { if (out) buf_puts(out, "bubblewrap (bwrap) not found in PATH; install bubblewrap or use always-approve\n"); return -1; }
    build_bwrap_argv(bwrap_bin, inner_argv, wc, sandbox, allow_net, hp, &av); *out_argv = av.items; return 0;
#elif defined(__APPLE__)
    Buf profile; build_seatbelt_profile(wc, sandbox, allow_net, hp, &profile);
    sa_push(&av, "/usr/bin/sandbox-exec"); sa_push(&av, "-p"); sa_push(&av, profile.data ? profile.data : "(version 1) (allow default)");
    for (size_t i = 0; inner_argv[i]; i++) sa_push(&av, inner_argv[i]);
    buf_free(&profile); *out_argv = av.items; return 0;
#else
    (void)wc; (void)allow_net; (void)hp; if (out) buf_puts(out, "sandboxing is only supported on Linux (bwrap) and macOS (sandbox-exec)\n"); return -1;
#endif
}

static int prepare_sandbox_argv(const char *cmd, const char *work_cwd, SandboxPreset sandbox,
                                bool allow_net, const HiddenPaths *hp, SbStrArr *av, Buf *out) {
    char *const inner[] = { "/bin/sh", "-c", (char *)cmd, NULL }; char **w = NULL;
    if (bs_sandbox_wrap_argv(inner, work_cwd, sandbox, allow_net, hp, &w, out) != 0) return -1;
    for (size_t i = 0; w && w[i]; i++) sa_push(av, w[i]);
    bs_free_env(w); return 0;
}

int run_sandboxed_cmd_bg(const char *cmd, const char *cwd, SandboxPreset sandbox, bool allow_net,
                         const HiddenPaths *hp, int timeout_ms, volatile sig_atomic_t *cancel_flag,
                         volatile sig_atomic_t *bg_flag, BgJobTable *bg_jobs, bool *out_backgrounded,
                         char *out_bg_id, size_t bg_id_cap, Buf *out, int *out_exit) {
    if (out_exit) { *out_exit = -1; } if (out_backgrounded) { *out_backgrounded = false; } if (out_bg_id && bg_id_cap > 0) { out_bg_id[0] = '\0'; }
    if (!cmd || !out) return -1;
    buf_clear(out); const char *work_cwd = (cwd && cwd[0]) ? cwd : "."; SbStrArr av = { 0 };
    if (prepare_sandbox_argv(cmd, work_cwd, sandbox, allow_net, hp, &av, out) != 0) { sa_free(&av); return -1; }
    char **envp = build_sanitized_env(); bool timed_out = false, cancelled = false, trunc = false; size_t total = 0;
    ProcOpts o = { .argv = av.items, .envp = envp, .cwd = work_cwd, .bg_cmd = cmd, .timeout_ms = timeout_ms,
                   .max_out = BS_SANDBOX_MAX_OUTPUT, .report_err = true, .cancel_flag = cancel_flag,
                   .bg_flag = bg_flag, .bg_jobs = bg_jobs, .out_bg_id = out_bg_id, .bg_id_cap = bg_id_cap };
    int rc = run_proc_core(&o, out, out_exit, &timed_out, &cancelled, &trunc, &total);
    bs_free_env(envp); sa_free(&av);
    if (rc < 0) return -1;
    if (rc == 1) { if (out_backgrounded) *out_backgrounded = true; return 0; }
    if (trunc) buf_printf(out, "\n...[output truncated: kept first 32 KB of %zu bytes]\n", total);
    if (cancelled) { buf_puts(out, "\n[command cancelled]\n"); if (out_exit) *out_exit = 130; }
    else if (timed_out) { buf_puts(out, "\n[command timed out]\n"); if (out_exit) *out_exit = 124; }
    return 0;
}

int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox, bool allow_net,
                      const HiddenPaths *hp, int timeout_ms, volatile sig_atomic_t *cancel_flag, Buf *out, int *out_exit) {
    return run_sandboxed_cmd_bg(cmd, cwd, sandbox, allow_net, hp, timeout_ms, cancel_flag, NULL, NULL, NULL, NULL, 0, out, out_exit);
}
