#include "bgjobs.h"

static int write_all_fd(int fd, const void *buf, size_t len) {
    const unsigned char *p = (const unsigned char *)buf;
    size_t off = 0;
    while (off < len) {
        ssize_t nw = write(fd, p + off, len - off);
        if (nw > 0) {
            off += (size_t)nw;
        } else if (nw < 0 && errno == EINTR) {
            continue;
        } else {
            return -1;
        }
    }
    return 0;
}

void bg_timespec_after_ms(struct timespec *ts, uint64_t delta_ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    uint64_t nsec = (uint64_t)ts->tv_nsec + (delta_ms % 1000ULL) * 1000000ULL;
    ts->tv_sec += (time_t)(delta_ms / 1000ULL + nsec / 1000000000ULL);
    ts->tv_nsec = (long)(nsec % 1000000000ULL);
}

void bg_send_group_signal(pid_t pgid, pid_t pid, int sig) {
    if (pgid > 0) {
        if (kill(-pgid, sig) == 0 || errno != ESRCH) return;
    }
    if (pid > 0) (void)kill(pid, sig);
}

static void *drainer_thread(void *arg) {
    BgJob *job = (BgJob *)arg;
    BgJobTable *tbl = job->tbl;

    bool eof = false;
    while (!eof) {
        struct pollfd pfd = { .fd = job->out_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, -1);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            for (;;) {
                char tmp[8192];
                ssize_t nr = read(job->out_fd, tmp, sizeof(tmp));
                if (nr > 0) {
                    if (job->log_fd >= 0) {
                        (void)write_all_fd(job->log_fd, tmp, (size_t)nr);
                    }
                    pthread_mutex_lock(&tbl->mu);
                    job->output_bytes += (size_t)nr;
                    pthread_mutex_unlock(&tbl->mu);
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

    if (job->out_fd >= 0) {
        close(job->out_fd);
        job->out_fd = -1;
    }
    if (job->log_fd >= 0) {
        close(job->log_fd);
        job->log_fd = -1;
    }

    int st = 0;
    pid_t wr;
    do {
        wr = waitpid(job->pid, &st, 0);
    } while (wr < 0 && errno == EINTR);

    int code = -1;
    if (wr == job->pid) {
        if (WIFEXITED(st)) code = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) code = 128 + WTERMSIG(st);
    }

    pthread_mutex_lock(&tbl->mu);
    job->exit_code = code;
    job->finished_ms = now_ms();
    job->done = true;
    pthread_cond_broadcast(&tbl->cv);
    pthread_mutex_unlock(&tbl->mu);
    return NULL;
}

BgJobTable *bg_jobs_new(void) {
    BgJobTable *tbl = (BgJobTable *)calloc(1, sizeof(*tbl));
    if (!tbl) return NULL;
    if (pthread_mutex_init(&tbl->mu, NULL) != 0) {
        free(tbl);
        return NULL;
    }
    if (pthread_cond_init(&tbl->cv, NULL) != 0) {
        pthread_mutex_destroy(&tbl->mu);
        free(tbl);
        return NULL;
    }
    return tbl;
}

void bg_jobs_free(BgJobTable *tbl) {
    if (!tbl) return;

    pthread_mutex_lock(&tbl->mu);
    bool any_active = false;
    for (size_t i = 0; i < tbl->len; i++) {
        if (!tbl->jobs[i]->done) {
            bg_send_group_signal(tbl->jobs[i]->pgid, tbl->jobs[i]->pid, SIGTERM);
            any_active = true;
        }
    }
    if (any_active) {
        uint64_t deadline = now_ms() + BG_KILL_GRACE_MS;
        for (;;) {
            bool still = false;
            for (size_t i = 0; i < tbl->len; i++) {
                if (!tbl->jobs[i]->done) { still = true; break; }
            }
            if (!still) break;
            uint64_t cur = now_ms();
            if (cur >= deadline) break;
            struct timespec ts;
            bg_timespec_after_ms(&ts, deadline - cur);
            pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
        }
        for (size_t i = 0; i < tbl->len; i++) {
            if (!tbl->jobs[i]->done) {
                bg_send_group_signal(tbl->jobs[i]->pgid, tbl->jobs[i]->pid, SIGKILL);
            }
        }
    }
    pthread_mutex_unlock(&tbl->mu);

    for (size_t i = 0; i < tbl->len; i++) {
        BgJob *job = tbl->jobs[i];
        if (job->thread_started) {
            pthread_join(job->thread, NULL);
            job->thread_started = false;
        }
        if (job->log_path[0]) (void)unlink(job->log_path);
        free(job->cmd);
        free(job);
    }

    free(tbl->jobs);
    pthread_cond_destroy(&tbl->cv);
    pthread_mutex_destroy(&tbl->mu);
    free(tbl);
}

size_t bg_active_count(BgJobTable *tbl) {
    if (!tbl) return 0;
    pthread_mutex_lock(&tbl->mu);
    size_t active = 0;
    for (size_t i = 0; i < tbl->len; i++) {
        if (!tbl->jobs[i]->done) active++;
    }
    pthread_mutex_unlock(&tbl->mu);
    return active;
}

int bg_adopt_running_child(BgJobTable *tbl, pid_t pid, pid_t pgid, int out_fd,
                           const char *cmd, const char *captured, size_t captured_len,
                           char *out_id, size_t id_cap) {
    if (!tbl || pid <= 0 || out_fd < 0) return -1;

    int fdf = fcntl(out_fd, F_GETFD, 0);
    if (fdf >= 0) (void)fcntl(out_fd, F_SETFD, fdf | FD_CLOEXEC);
    int fl = fcntl(out_fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(out_fd, F_SETFL, fl | O_NONBLOCK);

    BgJob *job = (BgJob *)calloc(1, sizeof(*job));
    if (!job) return -1;

    pthread_mutex_lock(&tbl->mu);
    size_t num = ++tbl->next_id;
    pthread_mutex_unlock(&tbl->mu);

    snprintf(job->id, sizeof(job->id), "bg_%zu", num);
    snprintf(job->log_path, sizeof(job->log_path), "/tmp/bscode-bg-%ld-%s.log",
             (long)getpid(), job->id);

    int log_fd = open(job->log_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (log_fd < 0) {
        free(job);
        return -1;
    }
    if (captured && captured_len > 0) {
        if (write_all_fd(log_fd, captured, captured_len) != 0) {
            close(log_fd);
            (void)unlink(job->log_path);
            free(job);
            return -1;
        }
    }

    job->tbl = tbl;
    job->pid = pid;
    job->pgid = (pgid > 0) ? pgid : pid;
    job->out_fd = out_fd;
    job->log_fd = log_fd;
    job->cmd = bs_strdup(cmd ? cmd : "");
    if (!job->cmd) {
        close(log_fd);
        (void)unlink(job->log_path);
        free(job);
        return -1;
    }
    job->started_ms = now_ms();
    job->output_bytes = (captured && captured_len > 0) ? captured_len : 0;
    job->exit_code = -1;
    job->done = false;

    pthread_mutex_lock(&tbl->mu);
    if (tbl->len == tbl->cap) {
        size_t ncap = tbl->cap ? tbl->cap * 2 : 8;
        BgJob **nj = (BgJob **)realloc(tbl->jobs, ncap * sizeof(BgJob *));
        if (!nj) {
            pthread_mutex_unlock(&tbl->mu);
            close(log_fd);
            (void)unlink(job->log_path);
            free(job->cmd);
            free(job);
            return -1;
        }
        tbl->jobs = nj;
        tbl->cap = ncap;
    }
    tbl->jobs[tbl->len++] = job;
    int rc = pthread_create(&job->thread, NULL, drainer_thread, job);
    if (rc != 0) {
        tbl->len--;
        pthread_mutex_unlock(&tbl->mu);
        close(log_fd);
        (void)unlink(job->log_path);
        free(job->cmd);
        free(job);
        return -1;
    }
    job->thread_started = true;
    pthread_mutex_unlock(&tbl->mu);

    if (out_id && id_cap > 0) snprintf(out_id, id_cap, "%s", job->id);
    return 0;
}

int bg_spawn_argv(BgJobTable *tbl, const char *prog, char *const argv[],
                  const char *cwd, const char *display_cmd,
                  char *out_id, size_t id_cap, Buf *err_out) {
    if (err_out) buf_clear(err_out);
    if (!tbl || !prog || !prog[0] || !argv || !argv[0]) {
        if (err_out) buf_puts(err_out, "invalid arguments to bg_spawn_argv\n");
        return -1;
    }

    const char *work_cwd = (cwd && cwd[0]) ? cwd : ".";
    int pfd[2];
    if (pipe(pfd) != 0) {
        if (err_out) buf_printf(err_out, "pipe failed: %s\n", strerror(errno));
        return -1;
    }
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) {
        if (err_out) buf_printf(err_out, "fork failed: %s\n", strerror(errno));
        close(pfd[0]);
        close(pfd[1]);
        free_env_list(envp);
        return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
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
        execve(prog, argv, envp);
        _exit(127);
    }

    (void)setpgid(pid, pid);
    close(pfd[1]);
    free_env_list(envp);

    if (bg_adopt_running_child(tbl, pid, pid, pfd[0],
                               display_cmd ? display_cmd : prog,
                               NULL, 0, out_id, id_cap) != 0) {
        close(pfd[0]);
        bg_send_group_signal(pid, pid, SIGKILL);
        int st = 0;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (err_out) buf_puts(err_out, "failed to adopt background process\n");
        return -1;
    }
    return 0;
}

int bg_spawn_cmd(BgJobTable *tbl, const char *cmd, const char *cwd,
                 SandboxPreset sandbox, bool allow_net, const HiddenPaths *hp,
                 char *out_id, size_t id_cap, Buf *err_out) {
    (void)sandbox;
    (void)allow_net;
    (void)hp;
    if (!cmd || !cmd[0]) {
        if (err_out) {
            buf_clear(err_out);
            buf_puts(err_out, "empty command\n");
        }
        return -1;
    }
    char sh_prog[] = "/bin/sh";
    char sh_flag[] = "-c";
    char *cmd_mut = bs_strdup(cmd);
    if (!cmd_mut) return -1;
    char *const argv[] = { sh_prog, sh_flag, cmd_mut, NULL };
    int rc = bg_spawn_argv(tbl, sh_prog, argv, cwd, cmd, out_id, id_cap, err_out);
    free(cmd_mut);
    return rc;
}
