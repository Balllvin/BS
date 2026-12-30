#include "bs_agent.h"

typedef struct {
    char id[32], cmd[512], log_path[256];
    uint64_t started_ms, finished_ms;
    size_t output_bytes;
    int exit_code;
    bool done;
} BgJobSnapshot;

static void timespec_after_ms(struct timespec *ts, uint64_t delta_ms) {
    clock_gettime(CLOCK_REALTIME, ts);
    uint64_t nsec = (uint64_t)ts->tv_nsec + (delta_ms % 1000ULL) * 1000000ULL;
    ts->tv_sec += (time_t)(delta_ms / 1000ULL + nsec / 1000000000ULL);
    ts->tv_nsec = (long)(nsec % 1000000000ULL);
}

static void send_group_signal(pid_t pgid, pid_t pid, int sig) {
    if (pgid > 0 && (kill(-pgid, sig) == 0 || errno != ESRCH)) return;
    if (pid > 0) (void)kill(pid, sig);
}

static void *drainer_thread(void *arg) {
    BgJob *job = (BgJob *)arg;
    BgJobTable *tbl = job->tbl;
    bool eof = false;
    while (!eof) {
        struct pollfd pfd = { .fd = job->out_fd, .events = POLLIN, .revents = 0 };
        int pr = poll(&pfd, 1, -1);
        if (pr < 0) { if (errno == EINTR) continue; break; }
        if (pr > 0 && (pfd.revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            for (;;) {
                char tmp[8192];
                ssize_t nr = read(job->out_fd, tmp, sizeof(tmp));
                if (nr > 0) {
                    if (job->log_fd >= 0 && bs_write_all_fd(job->log_fd, tmp, (size_t)nr) == 0) {
                        pthread_mutex_lock(&tbl->mu);
                        job->output_bytes += (size_t)nr;
                        pthread_mutex_unlock(&tbl->mu);
                    }
                } else if (nr == 0 || (nr < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    eof = true; break;
                } else if (errno != EINTR) break;
            }
        }
    }
    if (job->out_fd >= 0) { close(job->out_fd); job->out_fd = -1; }
    if (job->log_fd >= 0) { close(job->log_fd); job->log_fd = -1; }
    int st = 0;
    pid_t wr;
    do { wr = waitpid(job->pid, &st, 0); } while (wr < 0 && errno == EINTR);
    int code = (wr == job->pid) ? (WIFEXITED(st) ? WEXITSTATUS(st) : WIFSIGNALED(st) ? 128 + WTERMSIG(st) : -1) : -1;
    pthread_mutex_lock(&tbl->mu);
    job->exit_code = code;
    job->finished_ms = now_mono_ms();
    job->done = true;
    pthread_cond_broadcast(&tbl->cv);
    pthread_mutex_unlock(&tbl->mu);
    return NULL;
}

static bool all_jobs_done_locked(const BgJobTable *tbl) {
    for (size_t i = 0; i < tbl->len; i++) if (!tbl->jobs[i]->done) return false;
    return true;
}

/* Returns 0=done, 1=cancelled, 2=deadline, 3=backgrounded, 4=subagent_done. Caller holds tbl->mu. */
static int wait_locked_until(BgJobTable *tbl, const BgJob *job, uint64_t deadline,
                             volatile sig_atomic_t *cancel_flag, volatile sig_atomic_t *bg_flag,
                             bs_sub_wake_fn wake_cb, void *wake_ctx) {
    for (;;) {
        if (job ? job->done : all_jobs_done_locked(tbl)) return 0;
        if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE)) return 1;
        if (bg_flag && __atomic_load_n(bg_flag, __ATOMIC_ACQUIRE)) { __atomic_store_n(bg_flag, 0, __ATOMIC_RELEASE); return 3; }
        if (wake_cb && wake_cb(wake_ctx, NULL, NULL)) return 4;
        uint64_t cur = now_mono_ms();
        if (cur >= deadline) return 2;
        uint64_t rem = deadline - cur;
        uint64_t step = ((cancel_flag || bg_flag || wake_cb) && rem > BG_POLL_STEP_MS) ? BG_POLL_STEP_MS : rem;
        struct timespec ts; timespec_after_ms(&ts, step);
        pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
    }
}

BgJobTable *bg_jobs_new(void) {
    BgJobTable *tbl = (BgJobTable *)calloc(1, sizeof(*tbl));
    if (!tbl) return NULL;
    if (pthread_mutex_init(&tbl->mu, NULL) != 0) { free(tbl); return NULL; }
    if (pthread_cond_init(&tbl->cv, NULL) != 0) { pthread_mutex_destroy(&tbl->mu); free(tbl); return NULL; }
    return tbl;
}

void bg_jobs_free(BgJobTable *tbl) {
    if (!tbl) return;
    pthread_mutex_lock(&tbl->mu);
    bool any_active = false;
    for (size_t i = 0; i < tbl->len; i++) if (!tbl->jobs[i]->done) {
        send_group_signal(tbl->jobs[i]->pgid, tbl->jobs[i]->pid, SIGTERM);
        any_active = true;
    }
    if (any_active) {
        (void)wait_locked_until(tbl, NULL, now_mono_ms() + BG_KILL_GRACE_MS, NULL, NULL, NULL, NULL);
        for (size_t i = 0; i < tbl->len; i++) {
            if (!tbl->jobs[i]->done) send_group_signal(tbl->jobs[i]->pgid, tbl->jobs[i]->pid, SIGKILL);
        }
    }
    pthread_mutex_unlock(&tbl->mu);
    for (size_t i = 0; i < tbl->len; i++) {
        BgJob *job = tbl->jobs[i];
        if (job->thread_started) { pthread_join(job->thread, NULL); job->thread_started = false; }
        if (job->log_path[0]) (void)unlink(job->log_path);
        free(job->cmd); free(job);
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
    for (size_t i = 0; i < tbl->len; i++) if (!tbl->jobs[i]->done) active++;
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
    snprintf(job->log_path, sizeof(job->log_path), "/tmp/bscode-bg-%ld-XXXXXX", (long)getpid());
    int log_fd = mkstemp(job->log_path);
    if (log_fd < 0) { free(job); return -1; }
    (void)fcntl(log_fd, F_SETFD, FD_CLOEXEC); (void)fchmod(log_fd, 0600);
    if (captured && captured_len > 0 && bs_write_all_fd(log_fd, captured, captured_len) != 0) goto fail;

    job->tbl = tbl; job->pid = pid; job->pgid = (pgid > 0) ? pgid : pid;
    job->out_fd = out_fd; job->log_fd = log_fd;
    job->cmd = bs_strdup(cmd ? cmd : "");
    if (!job->cmd) goto fail;
    job->started_ms = now_mono_ms();
    job->output_bytes = (captured && captured_len > 0) ? captured_len : 0;
    job->exit_code = -1;

    pthread_mutex_lock(&tbl->mu);
    if (tbl->len == tbl->cap) {
        tbl->cap = tbl->cap ? tbl->cap * 2 : 8;
        BgJob **nj = (BgJob **)realloc(tbl->jobs, tbl->cap * sizeof(BgJob *));
        if (!nj) { pthread_mutex_unlock(&tbl->mu); goto fail; }
        tbl->jobs = nj;
    }
    tbl->jobs[tbl->len++] = job;
    if (pthread_create(&job->thread, NULL, drainer_thread, job) != 0) {
        tbl->len--; pthread_mutex_unlock(&tbl->mu); goto fail;
    }
    job->thread_started = true;
    pthread_mutex_unlock(&tbl->mu);
    if (out_id && id_cap > 0) snprintf(out_id, id_cap, "%s", job->id);
    return 0;

fail:
    close(log_fd); (void)unlink(job->log_path); free(job->cmd); free(job);
    return -1;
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
    if (pipe(pfd) != 0) { if (err_out) buf_printf(err_out, "pipe failed: %s\n", strerror(errno)); return -1; }
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC);
    (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);

    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) {
        if (err_out) buf_printf(err_out, "fork failed: %s\n", strerror(errno));
        close(pfd[0]); close(pfd[1]); free_env_list(envp);
        return -1;
    }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int dn = open("/dev/null", O_RDONLY);
        if (dn >= 0) { dup2(dn, STDIN_FILENO); if (dn > STDERR_FILENO) close(dn); }
        dup2(pfd[1], STDOUT_FILENO); dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        signal(SIGPIPE, SIG_DFL);
        if (chdir(work_cwd) != 0) _exit(127);
        execve(prog, argv, envp);
        _exit(127);
    }
    (void)setpgid(pid, pid);
    close(pfd[1]); free_env_list(envp);

    if (bg_adopt_running_child(tbl, pid, pid, pfd[0], display_cmd ? display_cmd : prog,
                               NULL, 0, out_id, id_cap) != 0) {
        close(pfd[0]); send_group_signal(pid, pid, SIGKILL);
        int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
        if (err_out) buf_puts(err_out, "failed to adopt background process\n");
        return -1;
    }
    return 0;
}

extern int bs_sandbox_wrap_argv(char *const inner_argv[], const char *work_cwd, SandboxPreset sandbox,
                                bool allow_net, const HiddenPaths *hp, char ***out_argv, Buf *out);

int bg_spawn_cmd(BgJobTable *tbl, const char *cmd, const char *cwd,
                 SandboxPreset sandbox, bool allow_net, const HiddenPaths *hp,
                 char *out_id, size_t id_cap, Buf *err_out) {
    if (err_out) buf_clear(err_out);
    if (!cmd || !cmd[0]) {
        if (err_out) buf_puts(err_out, "empty command\n");
        return -1;
    }
    char sh_prog[] = "/bin/sh", sh_flag[] = "-c", *cmd_mut = bs_strdup(cmd), **wargv = NULL;
    if (!cmd_mut) return -1;
    char *const inner[] = { sh_prog, sh_flag, cmd_mut, NULL };
    const char *wc = (cwd && cwd[0]) ? cwd : ".";
    if (bs_sandbox_wrap_argv(inner, wc, sandbox, allow_net, hp, &wargv, err_out) != 0) { free(cmd_mut); return -1; }
    int rc = bg_spawn_argv(tbl, wargv[0], wargv, wc, cmd, out_id, id_cap, err_out);
    bs_free_env(wargv); free(cmd_mut);
    return rc;
}

static int set_json_error(Buf *out, const char *msg) {
    buf_clear(out); buf_puts(out, "{\"error\":"); bs_jstr(out, msg ? msg : "error"); buf_push_c(out, '}');
    return -1;
}

static int write_json_out(Buf *out, const Json *v) { buf_clear(out); json_write(out, v); return 0; }

static Json *parse_tool_args(Arena *a, const char *args_json, Buf *out) {
    char jerr[128] = "";
    const char *raw = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(a, raw, strlen(raw), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) { set_json_error(out, jerr[0] ? jerr : "invalid JSON arguments"); return NULL; }
    return args;
}

static BgJob *job_find_locked(BgJobTable *tbl, const char *id) {
    if (!tbl || !id || !id[0]) return NULL;
    for (size_t i = 0; i < tbl->len; i++) if (strcmp(tbl->jobs[i]->id, id) == 0) return tbl->jobs[i];
    return NULL;
}

static void job_snapshot_locked(const BgJob *job, BgJobSnapshot *snap) {
    memset(snap, 0, sizeof(*snap));
    snprintf(snap->id, sizeof(snap->id), "%s", job->id);
    snprintf(snap->cmd, sizeof(snap->cmd), "%s", job->cmd ? job->cmd : "");
    snprintf(snap->log_path, sizeof(snap->log_path), "%s", job->log_path);
    snap->started_ms = job->started_ms; snap->finished_ms = job->finished_ms;
    snap->output_bytes = job->output_bytes; snap->exit_code = job->exit_code; snap->done = job->done;
}

static Json *snapshot_to_json(Arena *a, const BgJobSnapshot *snap) {
    Json *obj = json_new_obj(a);
    uint64_t end_ms = snap->done ? snap->finished_ms : now_mono_ms();
    json_obj_set(a, obj, "id", json_new_str(a, snap->id));
    json_obj_set(a, obj, "cmd", json_new_str(a, snap->cmd));
    json_obj_set(a, obj, "running", json_new_bool(a, !snap->done));
    json_obj_set(a, obj, "exit_code", snap->done ? json_new_num(a, (double)snap->exit_code) : json_new_null(a));
    json_obj_set(a, obj, "elapsed_ms", json_new_num(a, (double)(end_ms >= snap->started_ms ? end_ms - snap->started_ms : 0ULL)));
    json_obj_set(a, obj, "output_bytes", json_new_num(a, (double)snap->output_bytes));
    return obj;
}

static int read_log_output(const char *log_path, bool has_offset, uint64_t req_offset,
                           size_t max_bytes, Buf *out_data, uint64_t *out_offset,
                           uint64_t *out_next_offset, bool *out_truncated) {
    buf_clear(out_data); *out_offset = 0; *out_next_offset = 0; *out_truncated = false;
    int fd = open(log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) { close(fd); return -1; }
    uint64_t fsz = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL, start_off = 0;
    size_t to_read = 0;
    if (has_offset) {
        start_off = (req_offset > fsz) ? fsz : req_offset;
        to_read = (fsz - start_off > (uint64_t)max_bytes) ? max_bytes : (size_t)(fsz - start_off);
    } else {
        to_read = (fsz > (uint64_t)max_bytes) ? max_bytes : (size_t)fsz;
        start_off = fsz - (uint64_t)to_read;
    }
    if (to_read > 0) {
        if (lseek(fd, (off_t)start_off, SEEK_SET) == (off_t)-1) { close(fd); return -1; }
        buf_reserve(out_data, to_read);
        size_t got = 0;
        while (got < to_read) {
            ssize_t nr = read(fd, out_data->data + got, to_read - got);
            if (nr > 0) got += (size_t)nr;
            else if (nr == 0) break;
            else if (errno != EINTR) { close(fd); return -1; }
        }
        out_data->len = got; out_data->data[got] = '\0';
    }
    close(fd);
    *out_offset = start_off; *out_next_offset = start_off + (uint64_t)out_data->len;
    *out_truncated = has_offset ? (*out_next_offset < fsz) : (start_off > 0);
    return 0;
}

static void append_output_fields(Arena *a, Json *obj, const BgJobSnapshot *snap,
                                 bool has_offset, uint64_t req_offset, size_t max_bytes) {
    Buf data; buf_init(&data);
    uint64_t actual_off = 0, next_off = 0;
    bool trunc = false;
    if (read_log_output(snap->log_path, has_offset, req_offset, max_bytes,
                        &data, &actual_off, &next_off, &trunc) != 0) {
        int e = errno;
        buf_clear(&data);
        buf_printf(&data, "[failed to read job log %s: %s]", snap->log_path, strerror(e));
    }
    json_obj_set(a, obj, "output", json_new_strn(a, data.data ? data.data : "", data.len));
    json_obj_set(a, obj, "offset", json_new_num(a, (double)actual_off));
    json_obj_set(a, obj, "next_offset", json_new_num(a, (double)next_off));
    json_obj_set(a, obj, "truncated", json_new_bool(a, trunc));
    buf_free(&data);
}

static size_t parse_tail_bytes(const Json *args) {
    const Json *v = json_get(args, "tail_bytes");
    if (!v || v->kind != J_NUM || !isfinite(v->u.num)) return BG_DEFAULT_TAIL_BYTES;
    if (v->u.num <= 0.0) return 0;
    return (v->u.num >= (double)BG_MAX_TAIL_BYTES) ? BG_MAX_TAIL_BYTES : (size_t)v->u.num;
}

int bg_job_tool_exec_ex(BgJobTable *tbl, const char *args_json, volatile sig_atomic_t *cancel_flag,
                        volatile sig_atomic_t *bg_flag, bs_sub_wake_fn wake_cb, void *wake_ctx, Buf *out) {
    if (!out) return -1;
    buf_clear(out);
    if (!tbl) return set_json_error(out, "background job table unavailable");

    Arena a; arena_init(&a, 4096);
    Json *args = parse_tool_args(&a, args_json, out);
    if (!args) { arena_free(&a); return -1; }

    const char *action = json_str(args, "action", NULL), *id = json_str(args, "id", NULL);
    int rc = -1;
    if (!action || !action[0]) {
        set_json_error(out, "missing action (expected list, status, output, wait, or kill)");
    } else if (!strcmp(action, "list")) {
        Json *arr = json_new_arr(&a);
        pthread_mutex_lock(&tbl->mu);
        for (size_t i = 0; i < tbl->len; i++) {
            BgJobSnapshot snap; job_snapshot_locked(tbl->jobs[i], &snap);
            json_arr_push(&a, arr, snapshot_to_json(&a, &snap));
        }
        pthread_mutex_unlock(&tbl->mu);
        rc = write_json_out(out, arr);
    } else if (!id || !id[0]) {
        set_json_error(out, "missing job id");
    } else if (!strcmp(action, "status") || !strcmp(action, "output") ||
               !strcmp(action, "wait") || !strcmp(action, "kill")) {
        pthread_mutex_lock(&tbl->mu);
        BgJob *job = job_find_locked(tbl, id);
        if (!job) {
            pthread_mutex_unlock(&tbl->mu);
            set_json_error(out, "unknown job id");
        } else if (!strcmp(action, "wait")) {
            int timeout_ms = BG_DEFAULT_WAIT_MS;
            const Json *tv = json_get(args, "timeout_ms");
            if (tv && tv->kind == J_NUM && isfinite(tv->u.num)) {
                timeout_ms = (tv->u.num <= 0.0) ? 0
                           : (tv->u.num >= (double)BG_MAX_WAIT_MS) ? BG_MAX_WAIT_MS : (int)tv->u.num;
            }
            int wr = wait_locked_until(tbl, job, now_mono_ms() + (uint64_t)timeout_ms, cancel_flag, bg_flag, wake_cb, wake_ctx);
            BgJobSnapshot snap; job_snapshot_locked(job, &snap);
            pthread_mutex_unlock(&tbl->mu);
            Json *obj = snapshot_to_json(&a, &snap);
            json_obj_set(&a, obj, "timed_out", json_new_bool(&a, wr == 2));
            json_obj_set(&a, obj, "cancelled", json_new_bool(&a, wr == 1));
            if (wr == 3) json_obj_set(&a, obj, "backgrounded", json_new_bool(&a, true));
            if (wr == 4) json_obj_set(&a, obj, "subagent_done", json_new_bool(&a, true));
            append_output_fields(&a, obj, &snap, false, 0, parse_tail_bytes(args));
            rc = write_json_out(out, obj);
        } else if (!strcmp(action, "kill")) {
            bool was_done = job->done;
            if (!was_done) {
                pid_t pgid = job->pgid, pid = job->pid;
                send_group_signal(pgid, pid, SIGTERM);
                if (wait_locked_until(tbl, job, now_mono_ms() + BG_KILL_GRACE_MS, NULL, NULL, NULL, NULL) != 0) {
                    send_group_signal(pgid, pid, SIGKILL);
                    (void)wait_locked_until(tbl, job, now_mono_ms() + BG_KILL_GRACE_MS, NULL, NULL, NULL, NULL);
                }
            }
            BgJobSnapshot snap; job_snapshot_locked(job, &snap);
            pthread_mutex_unlock(&tbl->mu);
            Json *obj = snapshot_to_json(&a, &snap);
            json_obj_set(&a, obj, "killed", json_new_bool(&a, !was_done));
            rc = write_json_out(out, obj);
        } else {
            BgJobSnapshot snap; job_snapshot_locked(job, &snap);
            pthread_mutex_unlock(&tbl->mu);
            Json *obj = snapshot_to_json(&a, &snap);
            if (!strcmp(action, "output")) {
                const Json *off_v = json_get(args, "offset");
                bool has_offset = (off_v && off_v->kind == J_NUM && isfinite(off_v->u.num));
                uint64_t req_offset = (has_offset && off_v->u.num > 0.0) ? (uint64_t)off_v->u.num : 0ULL;
                append_output_fields(&a, obj, &snap, has_offset, req_offset, parse_tail_bytes(args));
            }
            rc = write_json_out(out, obj);
        }
    } else {
        set_json_error(out, "unknown action (expected list, status, output, wait, or kill)");
    }
    arena_free(&a);
    return rc;
}

int timer_tool_exec_ex(BgJobTable *tbl, const char *args_json, volatile sig_atomic_t *cancel_flag,
                       volatile sig_atomic_t *bg_flag, bs_sub_wake_fn wake_cb, void *wake_ctx, Buf *out) {
    if (!out) return -1;
    buf_clear(out); Arena a; arena_init(&a, 2048);
    Json *args = parse_tool_args(&a, args_json, out);
    if (!args) { arena_free(&a); return -1; }
    const char *until_id = json_str(args, "until_job_id", NULL);
    if (until_id && !until_id[0]) until_id = NULL;
    const char *note = json_str(args, "note", NULL);
    const Json *sv = json_get(args, "seconds"); double seconds = 0.0;
    if (sv && sv->kind == J_NUM && isfinite(sv->u.num)) seconds = sv->u.num;
    else if (until_id) seconds = 30.0;
    else { arena_free(&a); return set_json_error(out, "missing or invalid seconds"); }
    if (seconds < 0.1) seconds = 0.1; else if (seconds > 300.0) seconds = 300.0;
    bool until_is_sub = false;
    if (until_id) {
        BgJob *chk = NULL;
        if (tbl) { pthread_mutex_lock(&tbl->mu); chk = job_find_locked(tbl, until_id); pthread_mutex_unlock(&tbl->mu); }
        if (!chk && wake_cb) { (void)wake_cb(wake_ctx, until_id, &until_is_sub); }
        if (!chk && !until_is_sub) { arena_free(&a); return set_json_error(out, tbl ? "unknown until_job_id" : "background job table unavailable"); }
    }
    uint64_t wait_ms = (uint64_t)llround(seconds * 1000.0);
    if (wait_ms < 100ULL) wait_ms = 100ULL; else if (wait_ms > 300000ULL) wait_ms = 300000ULL;
    uint64_t start_ms = now_mono_ms(), deadline = start_ms + wait_ms;
    const char *reason = "elapsed"; BgJobSnapshot snap; bool have_snap = false;
    if (until_id && !until_is_sub) {
        pthread_mutex_lock(&tbl->mu); BgJob *job = job_find_locked(tbl, until_id);
        if (job) {
            int wr = wait_locked_until(tbl, job, deadline, cancel_flag, bg_flag, wake_cb, wake_ctx);
            reason = (wr == 0) ? "job_done" : (wr == 1) ? "cancelled" : (wr == 3) ? "backgrounded" : (wr == 4) ? "subagent_done" : "elapsed";
            job_snapshot_locked(job, &snap); have_snap = true;
        }
        pthread_mutex_unlock(&tbl->mu);
    } else {
        for (;;) {
            if (wake_cb && wake_cb(wake_ctx, until_is_sub ? until_id : NULL, NULL)) { reason = "subagent_done"; break; }
            if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE)) { reason = "cancelled"; break; }
            if (bg_flag && __atomic_load_n(bg_flag, __ATOMIC_ACQUIRE)) { __atomic_store_n(bg_flag, 0, __ATOMIC_RELEASE); reason = "backgrounded"; break; }
            uint64_t cur = now_mono_ms(); if (cur >= deadline) { reason = "elapsed"; break; }
            uint64_t rem = deadline - cur; bs_sleep_ms((int)((rem < BG_POLL_STEP_MS) ? rem : BG_POLL_STEP_MS));
        }
    }
    uint64_t end_ms = now_mono_ms();
    double waited_sec = (end_ms >= start_ms) ? (double)(end_ms - start_ms) / 1000.0 : 0.0;
    Json *res = json_new_obj(&a);
    json_obj_set(&a, res, "waited_sec", json_new_num(&a, round(waited_sec * 1000.0) / 1000.0));
    json_obj_set(&a, res, "reason", json_new_str(&a, reason));
    if (note) json_obj_set(&a, res, "note", json_new_str(&a, note));
    json_obj_set(&a, res, "job", have_snap ? snapshot_to_json(&a, &snap) : json_new_null(&a));
    write_json_out(out, res);
    arena_free(&a);
    return 0;
}
