#ifndef BS_SCREEN_INT_H
#define BS_SCREEN_INT_H

#include "screen.h"

#define SCREEN_ROOT_DIR "/tmp/bscode-screens"
#define SCREEN_DEF_WIDTH 1280
#define SCREEN_DEF_HEIGHT 800
#define SCREEN_DEF_IDLE_SEC 300
#define SCREEN_DEF_MAX_LIFE_SEC 1800
#define SCREEN_CMD_TIMEOUT_MS 15000
#define SCREEN_LAUNCH_TIMEOUT_MS 30000

typedef struct {
    const char *key;
    const char *val; /* NULL => unset */
} ScreenEnvOverride;

typedef struct {
    char id[64];
    int width;
    int height;
    int idle_timeout_sec;
    int max_lifetime_sec;
    uint64_t created_ms;
    uint64_t last_used_ms;
    uint64_t shot_seq;
    char state_dir[PATH_MAX];
    bool closing;
    int in_flight;

#ifdef __linux__
    pid_t sway_pid;
    pid_t *child_pids;
    size_t n_child_pids;
    size_t cap_child_pids;
    char wayland_display[128];
    char swaysock[PATH_MAX];
#endif

#ifdef __APPLE__
    pid_t target_pid;
    uint64_t target_window_id;
    char target_app[256];
    pid_t *owned_pids;
    size_t n_owned_pids;
    size_t cap_owned_pids;
    bool cua_available;
#endif
} ScreenSession;

struct ScreenMgr {
    pthread_mutex_t mu;
    pthread_cond_t stop_cond;
    pthread_cond_t state_cond;
    pthread_t watchdog;
    bool watchdog_started;
    bool stopping;
    uint64_t next_seq;
    ScreenSession **screens;
    size_t n_screens;
    size_t cap_screens;
};

void screen_sleep_ms(int ms);
int screen_json_err(Buf *out, const char *fmt, ...);
bool screen_valid_ident(const char *s, size_t max_len);
void screen_rm_state_dir(const char *state_dir);
void screen_kill_pid(pid_t pid, bool process_group);
char **screen_build_env(const ScreenEnvOverride *ov, size_t n_ov);
void screen_free_env(char **envp);
int screen_run_argv(char *const argv[], char *const envp[], const char *cwd,
                    int timeout_ms, Buf *out_combined, int *out_exit);
size_t screen_split_hotkey(const Json *args, char tokens[][32], size_t max_tokens);
const char *screen_json_str_any(const Json *obj, const char *k1, const char *k2, const char *def);
bool screen_json_has_num(const Json *obj, const char *key, double *out_val);

#ifdef __linux__
int screen_linux_create(ScreenSession *s, Buf *out);
void screen_linux_teardown(ScreenSession *s);
int screen_linux_action(ScreenMgr *mgr, ScreenSession *s, const char *action,
                        const Json *args, const char *cwd, Buf *out,
                        char *out_ss_path, size_t ss_cap);
#endif

#ifdef __APPLE__
bool screen_macos_find_cua(char *out, size_t cap);
int screen_macos_cua_call(const char *tool, const Json *payload, const char *ss_out_file,
                          int timeout_ms, Buf *raw_out, Buf *err_out);
int screen_macos_create(ScreenSession *s, const Json *args, const char *cwd, Buf *out);
void screen_macos_teardown(ScreenSession *s);
int screen_macos_action(ScreenMgr *mgr, ScreenSession *s, const char *action,
                        const Json *args, Buf *out,
                        char *out_ss_path, size_t ss_cap);
#endif

#endif
