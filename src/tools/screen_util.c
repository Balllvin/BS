#include "screen_int.h"

extern char **environ;

void screen_sleep_ms(int ms) {
    if (ms <= 0) return;
    struct timespec req = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

int screen_json_err(Buf *out, const char *fmt, ...) {
    char msg[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof(msg), fmt, ap);
    va_end(ap);
    buf_clear(out);
    buf_puts(out, "{\"ok\":false,\"error\":\"");
    json_escape_append(out, msg, strlen(msg));
    buf_puts(out, "\"}");
    return -1;
}

bool screen_valid_ident(const char *s, size_t max_len) {
    if (!s || !s[0]) return false;
    size_t len = strlen(s);
    if (len > max_len) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

static void rm_tree_under_root(const char *path) {
    if (!path || !path[0]) return;
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { (void)unlink(path); return; }
    DIR *dp = opendir(path);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char sub[PATH_MAX];
            int n = snprintf(sub, sizeof(sub), "%s/%s", path, de->d_name);
            if (n > 0 && (size_t)n < sizeof(sub)) rm_tree_under_root(sub);
        }
        closedir(dp);
    }
    (void)rmdir(path);
}

void screen_rm_state_dir(const char *state_dir) {
    size_t rlen = strlen(SCREEN_ROOT_DIR);
    if (!state_dir || strncmp(state_dir, SCREEN_ROOT_DIR, rlen) != 0 ||
        state_dir[rlen] != '/' || state_dir[rlen + 1] == '\0') return;
    rm_tree_under_root(state_dir);
}

void screen_kill_pid(pid_t pid, bool process_group) {
    if (pid <= 1) return;
    pid_t target = process_group ? -pid : pid;
    if (kill(target, SIGTERM) == 0) {
        for (int i = 0; i < 10; i++) {
            int st = 0;
            pid_t w = waitpid(pid, &st, WNOHANG);
            if (w == pid || (w < 0 && errno == ECHILD)) return;
            screen_sleep_ms(20);
        }
        (void)kill(target, SIGKILL);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
}

char **screen_build_env(const ScreenEnvOverride *ov, size_t n_ov) {
    size_t base_cnt = 0;
    if (environ) {
        while (environ[base_cnt]) base_cnt++;
    }
    char **out = (char **)calloc(base_cnt + n_ov + 1, sizeof(char *));
    if (!out) return NULL;

    size_t idx = 0;
    for (size_t i = 0; i < base_cnt; i++) {
        const char *eq = strchr(environ[i], '=');
        if (!eq) continue;
        size_t klen = (size_t)(eq - environ[i]);
        bool skip = false;
        for (size_t j = 0; j < n_ov; j++) {
            if (strlen(ov[j].key) == klen && strncmp(environ[i], ov[j].key, klen) == 0) {
                skip = true;
                break;
            }
        }
        if (!skip) out[idx++] = bs_strdup(environ[i]);
    }
    for (size_t j = 0; j < n_ov; j++) {
        if (!ov[j].val) continue;
        size_t need = strlen(ov[j].key) + 1 + strlen(ov[j].val) + 1;
        char *entry = (char *)malloc(need);
        if (!entry) { screen_free_env(out); return NULL; }
        snprintf(entry, need, "%s=%s", ov[j].key, ov[j].val);
        out[idx++] = entry;
    }
    out[idx] = NULL;
    return out;
}

void screen_free_env(char **envp) {
    if (!envp) return;
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
}

int screen_run_argv(char *const argv[], char *const envp[], const char *cwd,
                    int timeout_ms, Buf *out_combined, int *out_exit) {
    if (out_exit) *out_exit = -1;
    if (out_combined) buf_clear(out_combined);
    if (!argv || !argv[0]) return -1;

    char resolved[PATH_MAX];
    const char *exec_path = argv[0];
    if (envp != NULL && strchr(argv[0], '/') == NULL) {
        if (!find_in_path(argv[0], resolved, sizeof(resolved))) { errno = ENOENT; return -1; }
        exec_path = resolved;
    }

    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        int e = errno; close(pfd[0]); close(pfd[1]); errno = e; return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { (void)dup2(devnull, STDIN_FILENO); close(devnull); }
        (void)dup2(pfd[1], STDOUT_FILENO);
        (void)dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        if (envp) execve(exec_path, argv, envp);
        else execvp(exec_path, argv);
        _exit(127);
    }

    close(pfd[1]);
    int flags = fcntl(pfd[0], F_GETFL, 0);
    if (flags >= 0) (void)fcntl(pfd[0], F_SETFL, flags | O_NONBLOCK);

    uint64_t deadline = now_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : SCREEN_CMD_TIMEOUT_MS);
    bool timed_out = false;
    char tmp[4096];

    for (;;) {
        struct pollfd p = { pfd[0], POLLIN, 0 };
        uint64_t now = now_ms();
        int rem = (now >= deadline) ? 0 : (int)(deadline - now);
        if (rem > 250) rem = 250;
        int pr = poll(&p, 1, rem);
        if (pr > 0) {
            for (;;) {
                ssize_t nr = read(pfd[0], tmp, sizeof(tmp));
                if (nr > 0) {
                    if (out_combined && out_combined->len < (4U * 1024U * 1024U)) {
                        buf_push(out_combined, tmp, (size_t)nr);
                    }
                } else if (nr == 0) {
                    goto done_read;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else if (errno != EINTR) {
                    goto done_read;
                }
            }
        } else if (pr < 0 && errno != EINTR) {
            break;
        }
        if (now_ms() >= deadline) { timed_out = true; break; }
    }

done_read:
    close(pfd[0]);
    if (timed_out) {
        screen_kill_pid(pid, true);
        if (out_exit) *out_exit = -1;
        errno = ETIMEDOUT;
        return -1;
    }

    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (out_exit) *out_exit = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    return 0;
}

size_t screen_split_hotkey(const Json *args, char tokens[][32], size_t max_tokens) {
    size_t count = 0;
    Json *arr = json_get(args, "keys");
    if (arr && arr->kind == J_ARR) {
        for (size_t i = 0; i < arr->u.arr.len && count < max_tokens; i++) {
            Json *it = arr->u.arr.items[i];
            if (!it || it->kind != J_STR || !it->u.str.s[0]) continue;
            snprintf(tokens[count], 32, "%s", it->u.str.s);
            trim_ascii(tokens[count]);
            if (tokens[count][0]) count++;
        }
        return count;
    }

    const char *hk = screen_json_str_any(args, "hotkey", "keys", NULL);
    if (!hk || !hk[0]) return 0;

    char buf[256];
    snprintf(buf, sizeof(buf), "%s", hk);
    char *p = buf;
    while (*p && count < max_tokens) {
        char *plus = strchr(p, '+');
        if (plus) *plus = '\0';
        trim_ascii(p);
        if (p[0]) { snprintf(tokens[count], 32, "%s", p); count++; }
        if (!plus) break;
        p = plus + 1;
    }
    return count;
}

const char *screen_json_str_any(const Json *obj, const char *k1, const char *k2, const char *def) {
    const char *v = json_str(obj, k1, NULL);
    if (v && v[0]) return v;
    if (k2) {
        v = json_str(obj, k2, NULL);
        if (v && v[0]) return v;
    }
    return def;
}

bool screen_json_has_num(const Json *obj, const char *key, double *out_val) {
    Json *v = json_get(obj, key);
    if (!v || v->kind != J_NUM) return false;
    if (out_val) *out_val = v->u.num;
    return true;
}
