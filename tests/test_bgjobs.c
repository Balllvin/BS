#include "bgjobs.h"
#include <pthread.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_STR(a, b) do { \
    const char *_sa = (a), *_sb = (b); \
    if (_sa && _sb && strcmp(_sa, _sb) == 0) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s (got '%s', expected '%s')\n", \
        __FILE__, __LINE__, #a " == " #b, _sa ? _sa : "(null)", _sb ? _sb : "(null)"); } \
} while (0)

/*
 * Provide weak fallbacks for build_sanitized_env / free_env_list (defined in
 * src/sandbox.c) so standalone unit-test builds that omit sandbox.c link cleanly.
 */
#if defined(__GNUC__) || defined(__clang__)
#define BS_WEAK __attribute__((weak))
#else
#define BS_WEAK
#endif

extern char **environ;

static bool test_ascii_icontains(const char *hay, const char *needle) {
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

BS_WEAK char **build_sanitized_env(void) {
    size_t count = 0;
    if (environ) {
        while (environ[count]) count++;
    }
    char **out = (char **)calloc(count + 1, sizeof(char *));
    if (!out) abort();
    size_t w = 0;
    for (size_t i = 0; i < count; i++) {
        const char *entry = environ[i];
        const char *eq = strchr(entry, '=');
        size_t klen = eq ? (size_t)(eq - entry) : strlen(entry);
        char *kbuf = (char *)malloc(klen + 1);
        if (!kbuf) abort();
        memcpy(kbuf, entry, klen);
        kbuf[klen] = '\0';
        bool sens = test_ascii_icontains(kbuf, "KEY") ||
                    test_ascii_icontains(kbuf, "TOKEN") ||
                    test_ascii_icontains(kbuf, "SECRET");
        free(kbuf);
        if (!sens) out[w++] = bs_strdup(entry);
    }
    out[w] = NULL;
    return out;
}

BS_WEAK void free_env_list(char **envp) {
    if (!envp) return;
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
}

static Json *parse_buf_json(Arena *a, const Buf *b) {
    char err[128] = "";
    Json *j = json_parse(a, b->data ? b->data : "", b->len, err, sizeof(err));
    if (!j) fprintf(stderr, "JSON parse error: %s (raw='%s')\n", err, b->data ? b->data : "");
    return j;
}

typedef struct {
    volatile sig_atomic_t *flag;
    int delay_ms;
} CancelArgs;

static void *cancel_thread_fn(void *arg) {
    CancelArgs *ca = (CancelArgs *)arg;
    struct timespec ts;
    ts.tv_sec = ca->delay_ms / 1000;
    ts.tv_nsec = (long)(ca->delay_ms % 1000) * 1000000L;
    nanosleep(&ts, NULL);
    *ca->flag = 1;
    return NULL;
}

static void test_adopt_running_child(void) {
    BgJobTable *tbl = bg_jobs_new();
    CHECK(tbl != NULL);
    CHECK(bg_active_count(tbl) == 0);
    CHECK(bg_active_count(NULL) == 0);

    int pfd[2];
    CHECK(pipe(pfd) == 0);
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        setpgid(0, 0);
        close(pfd[0]);
        const char *msg1 = "part1\n";
        const char *msg2 = "part2\n";
        (void)write(pfd[1], msg1, strlen(msg1));
        struct timespec ts = { 0, 50000000L };
        nanosleep(&ts, NULL);
        (void)write(pfd[1], msg2, strlen(msg2));
        close(pfd[1]);
        _exit(7);
    }
    setpgid(pid, pid);
    close(pfd[1]);

    char id[32] = "";
    const char *captured = "part0\n";
    int rc = bg_adopt_running_child(tbl, pid, pid, pfd[0], "adopted-cmd",
                                    captured, strlen(captured), id, sizeof(id));
    CHECK(rc == 0);
    CHECK_STR(id, "bg_1");

    char log_path[256];
    snprintf(log_path, sizeof(log_path), "/tmp/bscode-bg-%ld-%s.log", (long)getpid(), id);
    struct stat st;
    CHECK(stat(log_path, &st) == 0);

    Buf out;
    buf_init(&out);
    char req[128];
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":5000}", id);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);

    Arena a;
    arena_init(&a, 2048);
    Json *res = parse_buf_json(&a, &out);
    CHECK(res != NULL && res->kind == J_OBJ);
    CHECK_STR(json_str(res, "id", ""), "bg_1");
    CHECK_STR(json_str(res, "cmd", ""), "adopted-cmd");
    CHECK(json_bool(res, "running", true) == false);
    CHECK(json_i64(res, "exit_code", -1) == 7);
    CHECK(json_i64(res, "output_bytes", -1) == 18);
    CHECK_STR(json_str(res, "output", ""), "part0\npart1\npart2\n");
    CHECK(json_bool(res, "timed_out", true) == false);
    CHECK(json_bool(res, "cancelled", true) == false);
    CHECK(bg_active_count(tbl) == 0);

    arena_free(&a);
    buf_free(&out);
    bg_jobs_free(tbl);
    CHECK(stat(log_path, &st) != 0);
}

static void test_spawn_list_status_output_pagination(void) {
    BgJobTable *tbl = bg_jobs_new();
    CHECK(tbl != NULL);

    setenv("BG_TEST_SECRET_TOKEN", "should_be_stripped", 1);
    setenv("BG_TEST_PLAIN", "visible_val", 1);

    char id1[32] = "";
    Buf err;
    buf_init(&err);
    int rc = bg_spawn_cmd(tbl,
        "printf 'ok=%s secret=%s\\n' \"$BG_TEST_PLAIN\" \"${BG_TEST_SECRET_TOKEN:-none}\"",
        "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id1, sizeof(id1), &err);
    CHECK(rc == 0);
    CHECK_STR(id1, "bg_1");

    Buf out;
    buf_init(&out);
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"wait\",\"id\":\"bg_1\",\"timeout_ms\":5000}", NULL, &out) == 0);
    Arena a;
    arena_init(&a, 4096);
    Json *j1 = parse_buf_json(&a, &out);
    CHECK(j1 != NULL);
    CHECK(json_bool(j1, "running", true) == false);
    CHECK(json_i64(j1, "exit_code", -1) == 0);
    CHECK_STR(json_str(j1, "output", ""), "ok=visible_val secret=none\n");

    /* Spawn job 2 producing > 10KB output for tail + offset tests */
    char id2[32] = "";
    rc = bg_spawn_cmd(tbl,
        "i=0; while [ $i -lt 1000 ]; do printf 'line-%04d-abcdef\\n' $i; i=$((i+1)); done",
        "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id2, sizeof(id2), &err);
    CHECK(rc == 0);
    CHECK_STR(id2, "bg_2");

    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"wait\",\"id\":\"bg_2\",\"timeout_ms\":10000}", NULL, &out) == 0);
    Json *j2 = parse_buf_json(&a, &out);
    CHECK(j2 != NULL && json_i64(j2, "exit_code", -1) == 0);
    CHECK(json_i64(j2, "output_bytes", 0) == 17000);
    CHECK(json_bool(j2, "truncated", false) == true);
    const char *tail_str = json_str(j2, "output", "");
    CHECK(strlen(tail_str) == 8192);
    CHECK(strstr(tail_str, "line-0999-abcdef\n") != NULL);

    /* Offset read */
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"output\",\"id\":\"bg_2\",\"offset\":0,\"tail_bytes\":17}", NULL, &out) == 0);
    Json *jo1 = parse_buf_json(&a, &out);
    CHECK(jo1 != NULL);
    CHECK_STR(json_str(jo1, "output", ""), "line-0000-abcdef\n");
    CHECK(json_i64(jo1, "offset", -1) == 0);
    CHECK(json_i64(jo1, "next_offset", -1) == 17);
    CHECK(json_bool(jo1, "truncated", false) == true);

    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"output\",\"id\":\"bg_2\",\"offset\":17,\"tail_bytes\":17}", NULL, &out) == 0);
    Json *jo2 = parse_buf_json(&a, &out);
    CHECK(jo2 != NULL);
    CHECK_STR(json_str(jo2, "output", ""), "line-0001-abcdef\n");
    CHECK(json_i64(jo2, "offset", -1) == 17);
    CHECK(json_i64(jo2, "next_offset", -1) == 34);

    /* List and status */
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"list\"}", NULL, &out) == 0);
    Json *jlist = parse_buf_json(&a, &out);
    CHECK(jlist != NULL && jlist->kind == J_ARR && jlist->u.arr.len == 2);
    CHECK_STR(json_str(jlist->u.arr.items[0], "id", ""), "bg_1");
    CHECK_STR(json_str(jlist->u.arr.items[1], "id", ""), "bg_2");

    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"status\",\"id\":\"bg_2\"}", NULL, &out) == 0);
    Json *jst = parse_buf_json(&a, &out);
    CHECK(jst != NULL);
    CHECK(json_i64(jst, "output_bytes", 0) == 17000);

    /* Error cases */
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"status\",\"id\":\"bg_999\"}", NULL, &out) == -1);
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"bogus\"}", NULL, &out) == -1);

    unsetenv("BG_TEST_SECRET_TOKEN");
    unsetenv("BG_TEST_PLAIN");
    arena_free(&a);
    buf_free(&out);
    buf_free(&err);
    bg_jobs_free(tbl);
}

static void test_wait_timeout_cancel_and_kill(void) {
    BgJobTable *tbl = bg_jobs_new();
    CHECK(tbl != NULL);

    char id1[32] = "";
    Buf err, out;
    buf_init(&err);
    buf_init(&out);

    CHECK(bg_spawn_cmd(tbl, "sleep 30", "/tmp", SANDBOX_DANGER_FULL_ACCESS,
                       false, NULL, id1, sizeof(id1), &err) == 0);
    CHECK(bg_active_count(tbl) == 1);

    /* Wait timeout */
    char req[128];
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":80}", id1);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Arena a;
    arena_init(&a, 2048);
    Json *wt = parse_buf_json(&a, &out);
    CHECK(wt != NULL);
    CHECK(json_bool(wt, "running", false) == true);
    CHECK(json_bool(wt, "timed_out", false) == true);
    CHECK(json_bool(wt, "cancelled", true) == false);

    /* Wait cancelled via cancel_flag */
    volatile sig_atomic_t cflag = 0;
    CancelArgs ca = { &cflag, 80 };
    pthread_t cthr;
    CHECK(pthread_create(&cthr, NULL, cancel_thread_fn, &ca) == 0);
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":5000}", id1);
    CHECK(bg_job_tool_exec(tbl, req, &cflag, &out) == 0);
    pthread_join(cthr, NULL);
    Json *wc = parse_buf_json(&a, &out);
    CHECK(wc != NULL);
    CHECK(json_bool(wc, "running", false) == true);
    CHECK(json_bool(wc, "cancelled", false) == true);

    /* Kill SIGTERM */
    snprintf(req, sizeof(req), "{\"action\":\"kill\",\"id\":\"%s\"}", id1);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *jk1 = parse_buf_json(&a, &out);
    CHECK(jk1 != NULL);
    CHECK(json_bool(jk1, "running", true) == false);
    CHECK(json_i64(jk1, "exit_code", 0) != 0);
    CHECK(bg_active_count(tbl) == 0);

    /* Kill process ignoring SIGTERM -> escalates to SIGKILL after 200ms */
    char id2[32] = "";
    CHECK(bg_spawn_cmd(tbl, "trap '' TERM; while true; do sleep 1; done", "/tmp",
                       SANDBOX_DANGER_FULL_ACCESS, false, NULL, id2, sizeof(id2), &err) == 0);
    struct timespec brief = { 0, 50000000L };
    nanosleep(&brief, NULL);
    snprintf(req, sizeof(req), "{\"action\":\"kill\",\"id\":\"%s\"}", id2);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *jk2 = parse_buf_json(&a, &out);
    CHECK(jk2 != NULL);
    CHECK(json_bool(jk2, "running", true) == false);
    CHECK(json_i64(jk2, "exit_code", 0) == 128 + SIGKILL);

    /* Also leave an active job to verify bg_jobs_free kills & cleans up */
    char id3[32] = "";
    CHECK(bg_spawn_cmd(tbl, "sleep 30", "/tmp", SANDBOX_DANGER_FULL_ACCESS,
                       false, NULL, id3, sizeof(id3), &err) == 0);
    CHECK(bg_active_count(tbl) == 1);
    char log3[256];
    snprintf(log3, sizeof(log3), "/tmp/bscode-bg-%ld-%s.log", (long)getpid(), id3);

    arena_free(&a);
    buf_free(&out);
    buf_free(&err);
    bg_jobs_free(tbl);

    struct stat st;
    CHECK(stat(log3, &st) != 0);
}

static void test_timer_tool(void) {
    BgJobTable *tbl = bg_jobs_new();
    CHECK(tbl != NULL);

    Buf out, err;
    buf_init(&out);
    buf_init(&err);
    Arena a;
    arena_init(&a, 2048);

    /* 1. Elapsed timer */
    uint64_t t0 = now_ms();
    CHECK(timer_tool_exec(tbl, "{\"seconds\":0.15,\"note\":\"ping\"}", NULL, &out) == 0);
    uint64_t dt = now_ms() - t0;
    CHECK(dt >= 120);
    Json *je = parse_buf_json(&a, &out);
    CHECK(je != NULL);
    CHECK_STR(json_str(je, "reason", ""), "elapsed");
    CHECK_STR(json_str(je, "note", ""), "ping");
    CHECK(json_num(je, "waited_sec", 0.0) >= 0.1);
    Json *jnull = json_get(je, "job");
    CHECK(jnull != NULL && jnull->kind == J_NULL);

    /* 2. Early wakeup when until_job_id finishes */
    char id1[32] = "";
    CHECK(bg_spawn_cmd(tbl, "sleep 0.15 && echo wake", "/tmp",
                       SANDBOX_DANGER_FULL_ACCESS, false, NULL, id1, sizeof(id1), &err) == 0);
    char req[128];
    snprintf(req, sizeof(req), "{\"seconds\":10,\"until_job_id\":\"%s\"}", id1);
    t0 = now_ms();
    CHECK(timer_tool_exec(tbl, req, NULL, &out) == 0);
    dt = now_ms() - t0;
    CHECK(dt < 3000);
    Json *jw = parse_buf_json(&a, &out);
    CHECK(jw != NULL);
    CHECK_STR(json_str(jw, "reason", ""), "job_done");
    Json *job_obj = json_get(jw, "job");
    CHECK(job_obj != NULL && job_obj->kind == J_OBJ);
    CHECK_STR(json_str(job_obj, "id", ""), id1);
    CHECK(json_bool(job_obj, "running", true) == false);
    CHECK(json_i64(job_obj, "exit_code", -1) == 0);

    /* 3. Cancelled timer */
    volatile sig_atomic_t cflag = 0;
    CancelArgs ca = { &cflag, 80 };
    pthread_t cthr;
    CHECK(pthread_create(&cthr, NULL, cancel_thread_fn, &ca) == 0);
    t0 = now_ms();
    CHECK(timer_tool_exec(tbl, "{\"seconds\":10}", &cflag, &out) == 0);
    dt = now_ms() - t0;
    pthread_join(cthr, NULL);
    CHECK(dt < 2000);
    Json *jc = parse_buf_json(&a, &out);
    CHECK(jc != NULL);
    CHECK_STR(json_str(jc, "reason", ""), "cancelled");

    /* 4. Error on unknown until_job_id */
    CHECK(timer_tool_exec(tbl, "{\"seconds\":1,\"until_job_id\":\"bg_999\"}", NULL, &out) == -1);
    CHECK(timer_tool_exec(tbl, "{}", NULL, &out) == -1);

    arena_free(&a);
    buf_free(&out);
    buf_free(&err);
    bg_jobs_free(tbl);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    test_adopt_running_child();
    test_spawn_list_status_output_pagination();
    test_wait_timeout_cancel_and_kill();
    test_timer_tool();
    printf("test_bgjobs: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
