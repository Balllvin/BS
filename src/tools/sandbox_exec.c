#include "sandbox_int.h"
#include "bgjobs.h"

#if defined(__linux__)
static void build_bwrap_argv(const char *bwrap_bin, const char *cmd, const char *cwd,
                             SandboxPreset sandbox, bool allow_net,
                             const HiddenPaths *hp, SbStrArr *av) {
    sb_sa_push(av, bwrap_bin);
    sb_sa_push(av, "--ro-bind"); sb_sa_push(av, "/"); sb_sa_push(av, "/");
    sb_sa_push(av, "--dev"); sb_sa_push(av, "/dev");
    sb_sa_push(av, "--proc"); sb_sa_push(av, "/proc");
    sb_sa_push(av, "--tmpfs"); sb_sa_push(av, "/tmp");
    if (!allow_net) sb_sa_push(av, "--unshare-net");

    char cwd_real[PATH_MAX];
    sb_resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
    if (sandbox == SANDBOX_WORKSPACE_WRITE) {
        sb_sa_push(av, "--bind"); sb_sa_push(av, cwd_real); sb_sa_push(av, cwd_real);
    }
    if (hp) {
        for (size_t i = 0; i < hp->n_paths; i++) {
            struct stat st;
            if (stat(hp->paths[i], &st) != 0) continue;
            char cp[PATH_MAX];
            sb_resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
            if (S_ISDIR(st.st_mode)) { sb_sa_push(av, "--tmpfs"); sb_sa_push(av, cp); }
            else { sb_sa_push(av, "--ro-bind"); sb_sa_push(av, "/dev/null"); sb_sa_push(av, cp); }
        }
    }
    sb_sa_push(av, "--chdir"); sb_sa_push(av, cwd_real);
    sb_sa_push(av, "--"); sb_sa_push(av, "/bin/sh"); sb_sa_push(av, "-c"); sb_sa_push(av, cmd);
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
    if (sb_is_dotenv_name(sl ? sl + 1 : p)) return true;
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
        sb_resolve_real_or_norm(cwd, cwd_real, sizeof(cwd_real));
        buf_puts(out, " (allow file-write* (subpath ");
        sb_append_quoted(out, cwd_real);
        buf_puts(out, ") (subpath \"/tmp\") (subpath \"/private/tmp\") "
                      "(subpath \"/var/folders\") (subpath \"/private/var/folders\"))");
    }
    if (!allow_net) buf_puts(out, " (deny network*)");
    if (hp) {
        for (size_t i = 0; i < hp->n_paths; i++) {
            char cp[PATH_MAX];
            sb_resolve_real_or_norm(hp->paths[i], cp, sizeof(cp));
            buf_printf(out, " (deny file-read* file-write* (%s ",
                       is_seatbelt_literal(hp->paths[i]) ? "literal" : "subpath");
            sb_append_quoted(out, cp);
            buf_puts(out, "))");
        }
    }
}
#endif

static int prepare_sandbox_argv(const char *cmd, const char *work_cwd, SandboxPreset sandbox,
                                bool allow_net, const HiddenPaths *hp,
                                SbStrArr *av, const char **out_prog, Buf *out) {
    if (sandbox == SANDBOX_DANGER_FULL_ACCESS) {
        *out_prog = "/bin/sh";
        sb_sa_push(av, *out_prog);
        sb_sa_push(av, "-c");
        sb_sa_push(av, cmd);
        return 0;
    }
#if defined(__linux__)
    char bwrap_bin[PATH_MAX];
    if (!find_in_path("bwrap", bwrap_bin, sizeof(bwrap_bin))) {
        buf_puts(out, "bubblewrap (bwrap) not found in PATH; "
                      "install bubblewrap or use always-approve\n");
        return -1;
    }
    build_bwrap_argv(bwrap_bin, cmd, work_cwd, sandbox, allow_net, hp, av);
    *out_prog = av->items[0];
    return 0;
#elif defined(__APPLE__)
    Buf profile;
    build_seatbelt_profile(work_cwd, sandbox, allow_net, hp, &profile);
    *out_prog = "/usr/bin/sandbox-exec";
    sb_sa_push(av, *out_prog);
    sb_sa_push(av, "-p");
    sb_sa_push(av, profile.data ? profile.data : "(version 1) (allow default)");
    sb_sa_push(av, "/bin/sh");
    sb_sa_push(av, "-c");
    sb_sa_push(av, cmd);
    buf_free(&profile);
    return 0;
#else
    (void)work_cwd; (void)allow_net; (void)hp;
    buf_puts(out, "sandboxing is only supported on Linux (bwrap) and macOS (sandbox-exec)\n");
    return -1;
#endif
}

int run_sandboxed_cmd_bg(const char *cmd, const char *cwd, SandboxPreset sandbox,
                         bool allow_net, const HiddenPaths *hp,
                         int timeout_ms, volatile sig_atomic_t *cancel_flag,
                         volatile sig_atomic_t *bg_flag, BgJobTable *bg_jobs,
                         bool *out_backgrounded, char *out_bg_id, size_t bg_id_cap,
                         Buf *out, int *out_exit) {
    if (out_exit) *out_exit = -1;
    if (out_backgrounded) *out_backgrounded = false;
    if (out_bg_id && bg_id_cap > 0) out_bg_id[0] = '\0';
    if (!cmd || !out) return -1;
    buf_clear(out);

    const char *work_cwd = (cwd && cwd[0]) ? cwd : ".";
    SbStrArr av = { 0 };
    const char *prog = NULL;
    if (prepare_sandbox_argv(cmd, work_cwd, sandbox, allow_net, hp, &av, &prog, out) != 0) {
        sb_sa_free(&av);
        return -1;
    }

    int pfd[2];
    if (pipe(pfd) != 0) {
        buf_printf(out, "pipe failed: %s\n", strerror(errno));
        sb_sa_free(&av);
        return -1;
    }
    fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) {
        buf_printf(out, "fork failed: %s\n", strerror(errno));
        close(pfd[0]);
        close(pfd[1]);
        free_env_list(envp);
        sb_sa_free(&av);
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
        close(pfd[0]);
        close(pfd[1]);
        signal(SIGPIPE, SIG_DFL);
        if (chdir(work_cwd) != 0) _exit(127);
        execve(prog, av.items, envp);
        _exit(127);
    }

    setpgid(pid, pid);
    close(pfd[1]);
    free_env_list(envp);
    sb_sa_free(&av);

    int fl = fcntl(pfd[0], F_GETFL, 0);
    if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);

    size_t total_bytes = 0;
    bool truncated = false, timed_out = false, cancelled = false, eof = false;
    uint64_t deadline = (timeout_ms > 0) ? (now_ms() + (uint64_t)timeout_ms) : 0;

    while (!eof) {
        if (cancel_flag && *cancel_flag) { cancelled = true; kill(-pid, SIGKILL); break; }
        if (bg_flag && *bg_flag) {
            *bg_flag = 0;
            if (bg_jobs &&
                bg_adopt_running_child(bg_jobs, pid, pid, pfd[0], cmd,
                                       out->data, out->len, out_bg_id, bg_id_cap) == 0) {
                if (out_backgrounded) *out_backgrounded = true;
                return 0;
            }
        }
        int poll_ms = (cancel_flag || bg_flag) ? 100 : -1;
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
                    eof = true;
                    break;
                } else if (errno == EINTR) {
                    continue;
                } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    break;
                } else {
                    eof = true;
                    break;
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

int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox,
                      bool allow_net, const HiddenPaths *hp,
                      int timeout_ms, volatile sig_atomic_t *cancel_flag,
                      Buf *out, int *out_exit) {
    return run_sandboxed_cmd_bg(cmd, cwd, sandbox, allow_net, hp,
                                timeout_ms, cancel_flag,
                                NULL, NULL, NULL, NULL, 0,
                                out, out_exit);
}
