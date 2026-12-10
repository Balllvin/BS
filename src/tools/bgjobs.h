#ifndef BS_BGJOBS_H
#define BS_BGJOBS_H

#include "bs.h"

#define BG_DEFAULT_TAIL_BYTES 8192U
#define BG_MAX_TAIL_BYTES     65536U
#define BG_DEFAULT_WAIT_MS    30000
#define BG_MAX_WAIT_MS        300000
#define BG_POLL_STEP_MS       100
#define BG_KILL_GRACE_MS      200

typedef struct BgJobTable BgJobTable;

typedef struct {
    BgJobTable *tbl;
    char id[32];
    char *cmd;
    char log_path[256];
    pid_t pid;
    pid_t pgid;
    int out_fd;
    int log_fd;
    uint64_t started_ms;
    uint64_t finished_ms;
    size_t output_bytes;
    int exit_code;
    bool done;
    pthread_t thread;
    bool thread_started;
} BgJob;

struct BgJobTable {
    pthread_mutex_t mu;
    pthread_cond_t cv;
    BgJob **jobs;
    size_t len;
    size_t cap;
    size_t next_id;
};

/* Lifecycle */
BgJobTable *bg_jobs_new(void);
void bg_jobs_free(BgJobTable *tbl);
size_t bg_active_count(BgJobTable *tbl);

/*
 * Adopt an already-spawned child process and its non-blocking output pipe fd.
 * Returns 0 on success (ownership of out_fd transfers to BgJobTable) or -1 on
 * error (caller retains out_fd). Writes the assigned "bg_N" id to out_id.
 */
int bg_adopt_running_child(BgJobTable *tbl, pid_t pid, pid_t pgid, int out_fd,
                           const char *cmd, const char *captured, size_t captured_len,
                           char *out_id, size_t id_cap);

/* Spawn an arbitrary argv vector directly in the background. */
int bg_spawn_argv(BgJobTable *tbl, const char *prog, char *const argv[],
                  const char *cwd, const char *display_cmd,
                  char *out_id, size_t id_cap, Buf *err_out);

/* Spawn a shell command in the background (/bin/sh -c fallback). */
int bg_spawn_cmd(BgJobTable *tbl, const char *cmd, const char *cwd,
                 SandboxPreset sandbox, bool allow_net, const HiddenPaths *hp,
                 char *out_id, size_t id_cap, Buf *err_out);

/* Tool executors */
int bg_job_tool_exec(BgJobTable *tbl, const char *args_json,
                     volatile sig_atomic_t *cancel_flag, Buf *out);

int timer_tool_exec(BgJobTable *tbl, const char *args_json,
                    volatile sig_atomic_t *cancel_flag, Buf *out);

/* Internal helpers shared between bgjobs_core.c and bgjobs_tools.c */
void bg_timespec_after_ms(struct timespec *ts, uint64_t delta_ms);
void bg_send_group_signal(pid_t pgid, pid_t pid, int sig);

#endif
