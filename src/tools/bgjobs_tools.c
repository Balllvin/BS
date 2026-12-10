#include "bgjobs.h"

typedef struct {
    char id[32];
    char cmd[512];
    char log_path[256];
    uint64_t started_ms;
    uint64_t finished_ms;
    size_t output_bytes;
    int exit_code;
    bool done;
} BgJobSnapshot;

static void sleep_step_ms(uint64_t ms) {
    if (ms == 0) return;
    struct timespec req;
    req.tv_sec = (time_t)(ms / 1000ULL);
    req.tv_nsec = (long)((ms % 1000ULL) * 1000000ULL);
    nanosleep(&req, NULL);
}

static void set_json_error(Buf *out, const char *msg) {
    Arena a;
    arena_init(&a, 512);
    Json *obj = json_new_obj(&a);
    json_obj_set(&a, obj, "error", json_new_str(&a, msg ? msg : "error"));
    buf_clear(out);
    json_write(out, obj);
    arena_free(&a);
}

static BgJob *job_find_locked(BgJobTable *tbl, const char *id) {
    if (!tbl || !id || !id[0]) return NULL;
    for (size_t i = 0; i < tbl->len; i++) {
        if (strcmp(tbl->jobs[i]->id, id) == 0) return tbl->jobs[i];
    }
    return NULL;
}

static void job_snapshot_locked(const BgJob *job, BgJobSnapshot *snap) {
    memset(snap, 0, sizeof(*snap));
    snprintf(snap->id, sizeof(snap->id), "%s", job->id);
    snprintf(snap->cmd, sizeof(snap->cmd), "%s", job->cmd ? job->cmd : "");
    snprintf(snap->log_path, sizeof(snap->log_path), "%s", job->log_path);
    snap->started_ms = job->started_ms;
    snap->finished_ms = job->finished_ms;
    snap->output_bytes = job->output_bytes;
    snap->exit_code = job->exit_code;
    snap->done = job->done;
}

static Json *snapshot_to_json(Arena *a, const BgJobSnapshot *snap) {
    Json *obj = json_new_obj(a);
    uint64_t end_ms = snap->done ? snap->finished_ms : now_ms();
    uint64_t elapsed_ms = (end_ms >= snap->started_ms) ? (end_ms - snap->started_ms) : 0ULL;
    json_obj_set(a, obj, "id", json_new_str(a, snap->id));
    json_obj_set(a, obj, "cmd", json_new_str(a, snap->cmd));
    json_obj_set(a, obj, "running", json_new_bool(a, !snap->done));
    json_obj_set(a, obj, "exit_code",
                 snap->done ? json_new_num(a, (double)snap->exit_code) : json_new_null(a));
    json_obj_set(a, obj, "elapsed_ms", json_new_num(a, (double)elapsed_ms));
    json_obj_set(a, obj, "output_bytes", json_new_num(a, (double)snap->output_bytes));
    return obj;
}

static int read_log_output(const char *log_path, bool has_offset, uint64_t req_offset,
                           size_t max_bytes, Buf *out_data, uint64_t *out_offset,
                           uint64_t *out_next_offset, bool *out_truncated) {
    buf_clear(out_data);
    *out_offset = 0;
    *out_next_offset = 0;
    *out_truncated = false;

    int fd = open(log_path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0) {
        close(fd);
        return -1;
    }
    uint64_t file_size = (st.st_size > 0) ? (uint64_t)st.st_size : 0ULL;

    uint64_t start_off = 0;
    size_t to_read = 0;
    if (has_offset) {
        start_off = (req_offset > file_size) ? file_size : req_offset;
        uint64_t avail = file_size - start_off;
        to_read = (avail > (uint64_t)max_bytes) ? max_bytes : (size_t)avail;
    } else {
        to_read = (file_size > (uint64_t)max_bytes) ? max_bytes : (size_t)file_size;
        start_off = file_size - (uint64_t)to_read;
    }

    if (to_read > 0) {
        if (lseek(fd, (off_t)start_off, SEEK_SET) == (off_t)-1) {
            close(fd);
            return -1;
        }
        buf_reserve(out_data, to_read);
        size_t got = 0;
        while (got < to_read) {
            ssize_t nr = read(fd, out_data->data + got, to_read - got);
            if (nr > 0) {
                got += (size_t)nr;
            } else if (nr == 0) {
                break;
            } else if (errno == EINTR) {
                continue;
            } else {
                close(fd);
                return -1;
            }
        }
        out_data->len = got;
        out_data->data[got] = '\0';
    }
    close(fd);

    *out_offset = start_off;
    *out_next_offset = start_off + (uint64_t)out_data->len;
    *out_truncated = has_offset ? (*out_next_offset < file_size) : (start_off > 0);
    return 0;
}

static void append_output_fields(Arena *a, Json *obj, const BgJobSnapshot *snap,
                                 bool has_offset, uint64_t req_offset, size_t max_bytes) {
    Buf data;
    buf_init(&data);
    uint64_t actual_off = 0, next_off = 0;
    bool trunc = false;
    if (read_log_output(snap->log_path, has_offset, req_offset, max_bytes,
                        &data, &actual_off, &next_off, &trunc) != 0) {
        buf_clear(&data);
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
    if (v->u.num >= (double)BG_MAX_TAIL_BYTES) return BG_MAX_TAIL_BYTES;
    return (size_t)v->u.num;
}

static int bg_tool_list(BgJobTable *tbl, Buf *out) {
    Arena a;
    arena_init(&a, 2048);
    Json *arr = json_new_arr(&a);

    pthread_mutex_lock(&tbl->mu);
    for (size_t i = 0; i < tbl->len; i++) {
        BgJobSnapshot snap;
        job_snapshot_locked(tbl->jobs[i], &snap);
        json_arr_push(&a, arr, snapshot_to_json(&a, &snap));
    }
    pthread_mutex_unlock(&tbl->mu);

    buf_clear(out);
    json_write(out, arr);
    arena_free(&a);
    return 0;
}

static int bg_tool_status(BgJobTable *tbl, const char *id, Buf *out) {
    pthread_mutex_lock(&tbl->mu);
    BgJob *job = job_find_locked(tbl, id);
    if (!job) {
        pthread_mutex_unlock(&tbl->mu);
        set_json_error(out, "unknown job id");
        return -1;
    }
    BgJobSnapshot snap;
    job_snapshot_locked(job, &snap);
    pthread_mutex_unlock(&tbl->mu);

    Arena a;
    arena_init(&a, 1024);
    buf_clear(out);
    json_write(out, snapshot_to_json(&a, &snap));
    arena_free(&a);
    return 0;
}

static int bg_tool_output(BgJobTable *tbl, const char *id, const Json *args, Buf *out) {
    pthread_mutex_lock(&tbl->mu);
    BgJob *job = job_find_locked(tbl, id);
    if (!job) {
        pthread_mutex_unlock(&tbl->mu);
        set_json_error(out, "unknown job id");
        return -1;
    }
    BgJobSnapshot snap;
    job_snapshot_locked(job, &snap);
    pthread_mutex_unlock(&tbl->mu);

    const Json *off_v = json_get(args, "offset");
    bool has_offset = (off_v && off_v->kind == J_NUM && isfinite(off_v->u.num));
    uint64_t req_offset = 0;
    if (has_offset && off_v->u.num > 0.0) req_offset = (uint64_t)off_v->u.num;
    size_t max_bytes = parse_tail_bytes(args);

    Arena a;
    arena_init(&a, 4096);
    Json *obj = snapshot_to_json(&a, &snap);
    append_output_fields(&a, obj, &snap, has_offset, req_offset, max_bytes);
    buf_clear(out);
    json_write(out, obj);
    arena_free(&a);
    return 0;
}

static int bg_tool_wait(BgJobTable *tbl, const char *id, const Json *args,
                        volatile sig_atomic_t *cancel_flag, Buf *out) {
    int timeout_ms = BG_DEFAULT_WAIT_MS;
    const Json *tv = json_get(args, "timeout_ms");
    if (tv && tv->kind == J_NUM && isfinite(tv->u.num)) {
        if (tv->u.num <= 0.0) timeout_ms = 0;
        else if (tv->u.num >= (double)BG_MAX_WAIT_MS) timeout_ms = BG_MAX_WAIT_MS;
        else timeout_ms = (int)tv->u.num;
    }
    size_t tail_bytes = parse_tail_bytes(args);

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    bool cancelled = false;
    bool timed_out = false;

    pthread_mutex_lock(&tbl->mu);
    BgJob *job = job_find_locked(tbl, id);
    if (!job) {
        pthread_mutex_unlock(&tbl->mu);
        set_json_error(out, "unknown job id");
        return -1;
    }
    while (!job->done) {
        if (cancel_flag && *cancel_flag) {
            cancelled = true;
            break;
        }
        uint64_t cur = now_ms();
        if (cur >= deadline) {
            timed_out = true;
            break;
        }
        uint64_t rem = deadline - cur;
        uint64_t step = (rem < BG_POLL_STEP_MS) ? rem : BG_POLL_STEP_MS;
        struct timespec ts;
        bg_timespec_after_ms(&ts, step);
        pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
    }
    BgJobSnapshot snap;
    job_snapshot_locked(job, &snap);
    pthread_mutex_unlock(&tbl->mu);

    Arena a;
    arena_init(&a, 4096);
    Json *obj = snapshot_to_json(&a, &snap);
    json_obj_set(&a, obj, "timed_out", json_new_bool(&a, timed_out));
    json_obj_set(&a, obj, "cancelled", json_new_bool(&a, cancelled));
    append_output_fields(&a, obj, &snap, false, 0, tail_bytes);
    buf_clear(out);
    json_write(out, obj);
    arena_free(&a);
    return 0;
}

static int bg_tool_kill(BgJobTable *tbl, const char *id, Buf *out) {
    pthread_mutex_lock(&tbl->mu);
    BgJob *job = job_find_locked(tbl, id);
    if (!job) {
        pthread_mutex_unlock(&tbl->mu);
        set_json_error(out, "unknown job id");
        return -1;
    }
    bool was_done = job->done;
    pid_t pgid = job->pgid;
    pid_t pid = job->pid;

    if (!was_done) {
        bg_send_group_signal(pgid, pid, SIGTERM);
        uint64_t deadline = now_ms() + BG_KILL_GRACE_MS;
        while (!job->done) {
            uint64_t cur = now_ms();
            if (cur >= deadline) break;
            struct timespec ts;
            bg_timespec_after_ms(&ts, deadline - cur);
            pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
        }
        if (!job->done) {
            bg_send_group_signal(pgid, pid, SIGKILL);
            uint64_t kill_deadline = now_ms() + BG_KILL_GRACE_MS;
            while (!job->done) {
                uint64_t cur = now_ms();
                if (cur >= kill_deadline) break;
                struct timespec ts;
                bg_timespec_after_ms(&ts, kill_deadline - cur);
                pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
            }
        }
    }

    BgJobSnapshot snap;
    job_snapshot_locked(job, &snap);
    pthread_mutex_unlock(&tbl->mu);

    Arena a;
    arena_init(&a, 1024);
    Json *obj = snapshot_to_json(&a, &snap);
    json_obj_set(&a, obj, "killed", json_new_bool(&a, !was_done));
    buf_clear(out);
    json_write(out, obj);
    arena_free(&a);
    return 0;
}

int bg_job_tool_exec(BgJobTable *tbl, const char *args_json,
                     volatile sig_atomic_t *cancel_flag, Buf *out) {
    if (!out) return -1;
    buf_clear(out);
    if (!tbl) {
        set_json_error(out, "background job table unavailable");
        return -1;
    }

    Arena a;
    arena_init(&a, 2048);
    char jerr[128] = "";
    const char *raw = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(&a, raw, strlen(raw), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) {
        arena_free(&a);
        set_json_error(out, jerr[0] ? jerr : "invalid JSON arguments");
        return -1;
    }

    const char *action = json_str(args, "action", NULL);
    const char *id = json_str(args, "id", NULL);

    int rc = -1;
    if (!action || !action[0]) {
        set_json_error(out, "missing action (expected list, status, output, wait, or kill)");
    } else if (strcmp(action, "list") == 0) {
        rc = bg_tool_list(tbl, out);
    } else if (!id || !id[0]) {
        set_json_error(out, "missing job id");
    } else if (strcmp(action, "status") == 0) {
        rc = bg_tool_status(tbl, id, out);
    } else if (strcmp(action, "output") == 0) {
        rc = bg_tool_output(tbl, id, args, out);
    } else if (strcmp(action, "wait") == 0) {
        rc = bg_tool_wait(tbl, id, args, cancel_flag, out);
    } else if (strcmp(action, "kill") == 0) {
        rc = bg_tool_kill(tbl, id, out);
    } else {
        set_json_error(out, "unknown action (expected list, status, output, wait, or kill)");
    }

    arena_free(&a);
    return rc;
}

int timer_tool_exec(BgJobTable *tbl, const char *args_json,
                    volatile sig_atomic_t *cancel_flag, Buf *out) {
    if (!out) return -1;
    buf_clear(out);

    Arena a;
    arena_init(&a, 2048);
    char jerr[128] = "";
    const char *raw = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(&a, raw, strlen(raw), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) {
        arena_free(&a);
        set_json_error(out, jerr[0] ? jerr : "invalid JSON arguments");
        return -1;
    }

    const char *until_id = json_str(args, "until_job_id", NULL);
    if (until_id && !until_id[0]) until_id = NULL;
    const char *note = json_str(args, "note", NULL);

    const Json *sv = json_get(args, "seconds");
    double seconds = 0.0;
    if (sv && sv->kind == J_NUM && isfinite(sv->u.num)) {
        seconds = sv->u.num;
    } else if (until_id) {
        seconds = 30.0;
    } else {
        arena_free(&a);
        set_json_error(out, "missing or invalid seconds");
        return -1;
    }
    if (seconds < 0.1) seconds = 0.1;
    if (seconds > 300.0) seconds = 300.0;

    if (until_id) {
        if (!tbl) {
            arena_free(&a);
            set_json_error(out, "background job table unavailable");
            return -1;
        }
        pthread_mutex_lock(&tbl->mu);
        BgJob *chk = job_find_locked(tbl, until_id);
        pthread_mutex_unlock(&tbl->mu);
        if (!chk) {
            arena_free(&a);
            set_json_error(out, "unknown until_job_id");
            return -1;
        }
    }

    uint64_t wait_ms = (uint64_t)llround(seconds * 1000.0);
    if (wait_ms < 100ULL) wait_ms = 100ULL;
    if (wait_ms > 300000ULL) wait_ms = 300000ULL;

    uint64_t start_ms = now_ms();
    uint64_t deadline = start_ms + wait_ms;
    const char *reason = "elapsed";
    BgJobSnapshot snap;
    bool have_snap = false;

    if (until_id) {
        pthread_mutex_lock(&tbl->mu);
        BgJob *job = job_find_locked(tbl, until_id);
        for (;;) {
            if (!job) {
                reason = "elapsed";
                break;
            }
            if (job->done) {
                reason = "job_done";
                break;
            }
            if (cancel_flag && *cancel_flag) {
                reason = "cancelled";
                break;
            }
            uint64_t cur = now_ms();
            if (cur >= deadline) {
                reason = "elapsed";
                break;
            }
            uint64_t rem = deadline - cur;
            uint64_t step = (rem < BG_POLL_STEP_MS) ? rem : BG_POLL_STEP_MS;
            struct timespec ts;
            bg_timespec_after_ms(&ts, step);
            pthread_cond_timedwait(&tbl->cv, &tbl->mu, &ts);
        }
        if (job) {
            job_snapshot_locked(job, &snap);
            have_snap = true;
        }
        pthread_mutex_unlock(&tbl->mu);
    } else {
        for (;;) {
            if (cancel_flag && *cancel_flag) {
                reason = "cancelled";
                break;
            }
            uint64_t cur = now_ms();
            if (cur >= deadline) {
                reason = "elapsed";
                break;
            }
            uint64_t rem = deadline - cur;
            uint64_t step = (rem < BG_POLL_STEP_MS) ? rem : BG_POLL_STEP_MS;
            sleep_step_ms(step);
        }
    }

    uint64_t end_ms = now_ms();
    double waited_sec = (end_ms >= start_ms) ? (double)(end_ms - start_ms) / 1000.0 : 0.0;
    waited_sec = round(waited_sec * 1000.0) / 1000.0;

    Json *res = json_new_obj(&a);
    json_obj_set(&a, res, "waited_sec", json_new_num(&a, waited_sec));
    json_obj_set(&a, res, "reason", json_new_str(&a, reason));
    if (note) json_obj_set(&a, res, "note", json_new_str(&a, note));
    json_obj_set(&a, res, "job", have_snap ? snapshot_to_json(&a, &snap) : json_new_null(&a));

    buf_clear(out);
    json_write(out, res);
    arena_free(&a);
    return 0;
}
