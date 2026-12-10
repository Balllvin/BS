#include "screen.h"
#include <sys/stat.h>
#include <unistd.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

static void sleep_ms_test(int ms) {
    struct timespec req = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&req, &req) == -1 && errno == EINTR) {}
}

static Json *parse_buf(Arena *a, const Buf *b) {
    char err[128] = "";
    if (!b || !b->data) return NULL;
    return json_parse(a, b->data, b->len, err, sizeof(err));
}

static bool dir_exists(const char *path) {
    struct stat st;
    return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool has_headless_screen_deps(void) {
#ifdef __linux__
    char bin[PATH_MAX];
    return find_in_path("sway", bin, sizeof(bin));
#else
    return true;
#endif
}

static void test_validation_errors(ScreenMgr *mgr) {
    Buf out; buf_init(&out);
    char ss[PATH_MAX] = "stale";

    CHECK(screen_tool_exec(NULL, "{\"action\":\"list\"}", NULL, &out, ss, sizeof(ss)) == -1);
    CHECK(ss[0] == '\0');
    CHECK(screen_tool_exec(mgr, "{bad json", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"bogus\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"width\":10,\"height\":800}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"../evil\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"a/b\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"close\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"close\",\"screen_id\":\"missing\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"click\",\"x\":10,\"y\":20}", NULL, &out, NULL, 0) == -1);

    buf_free(&out);
}

static void test_lifecycle_and_crud(void) {
    if (!has_headless_screen_deps()) {
        printf("SKIP test_lifecycle_and_crud (sway not in PATH)\n");
        return;
    }

    ScreenMgr *mgr = screen_mgr_new();
    CHECK(mgr != NULL);
    Buf out; buf_init(&out);

    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"width\":1024,\"height\":768}", NULL, &out, NULL, 0) == 0);
    Arena a1; arena_init(&a1, 2048);
    Json *r1 = parse_buf(&a1, &out);
    CHECK(r1 && json_bool(r1, "ok", false));
    CHECK(strcmp(json_str(r1, "screen_id", ""), "screen_1") == 0);
    CHECK(json_i64(r1, "width", 0) == 1024);
    CHECK(json_i64(r1, "height", 0) == 768);
    const char *dir1 = json_str(r1, "state_dir", "");
    CHECK(dir_exists(dir1));

    /* Duplicate screen_id must fail */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"screen_1\"}", NULL, &out, NULL, 0) == -1);

    /* Create second screen with custom id */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"custom_2\"}", NULL, &out, NULL, 0) == 0);
    Arena a2; arena_init(&a2, 2048);
    Json *r2 = parse_buf(&a2, &out);
    CHECK(r2 && json_bool(r2, "ok", false));
    CHECK(strcmp(json_str(r2, "screen_id", ""), "custom_2") == 0);
    const char *dir2 = json_str(r2, "state_dir", "");
    CHECK(dir_exists(dir2));

    /* Multiple active screens: omitting screen_id must fail */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"click\",\"x\":1,\"y\":1}", NULL, &out, NULL, 0) == -1);

    /* List shows 2 screens */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"list\"}", NULL, &out, NULL, 0) == 0);
    Arena a3; arena_init(&a3, 4096);
    Json *rl = parse_buf(&a3, &out);
    CHECK(rl && json_bool(rl, "ok", false) && json_i64(rl, "count", -1) == 2);

    /* Close specific screen */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"close\",\"screen_id\":\"screen_1\"}", NULL, &out, NULL, 0) == 0);
    CHECK(!dir_exists(dir1));
    CHECK(dir_exists(dir2));

    /* Input validation against surviving screen */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"launch\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"drag\",\"from_x\":1}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"type\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"key\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"hotkey\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"focus\"}", NULL, &out, NULL, 0) == -1);

    /* Close all */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"close\",\"screen_id\":\"all\"}", NULL, &out, NULL, 0) == 0);
    CHECK(!dir_exists(dir2));

    CHECK(screen_tool_exec(mgr, "{\"action\":\"list\"}", NULL, &out, NULL, 0) == 0);
    Arena a4; arena_init(&a4, 2048);
    Json *rl2 = parse_buf(&a4, &out);
    CHECK(rl2 && json_i64(rl2, "count", -1) == 0);

    arena_free(&a4);
    arena_free(&a3);
    arena_free(&a2);
    arena_free(&a1);
    buf_free(&out);
    screen_mgr_free(mgr);
}

static void test_watchdog_expiry(void) {
    if (!has_headless_screen_deps()) {
        printf("SKIP test_watchdog_expiry (sway not in PATH)\n");
        return;
    }

    ScreenMgr *mgr = screen_mgr_new();
    CHECK(mgr != NULL);
    Buf out; buf_init(&out);

    CHECK(screen_tool_exec(mgr,
        "{\"action\":\"create\",\"screen_id\":\"idle_test\",\"idle_timeout_sec\":1,\"max_lifetime_sec\":30}",
        NULL, &out, NULL, 0) == 0);
    Arena a1; arena_init(&a1, 2048);
    Json *r1 = parse_buf(&a1, &out);
    CHECK(r1 && json_bool(r1, "ok", false));
    char dir_idle[PATH_MAX];
    snprintf(dir_idle, sizeof(dir_idle), "%s", json_str(r1, "state_dir", ""));
    CHECK(dir_exists(dir_idle));

    /* Wait > 2s for 1s watchdog tick + >1000ms idle delta */
    sleep_ms_test(2300);

    CHECK(screen_tool_exec(mgr, "{\"action\":\"list\"}", NULL, &out, NULL, 0) == 0);
    Arena a2; arena_init(&a2, 2048);
    Json *rl = parse_buf(&a2, &out);
    CHECK(rl && json_i64(rl, "count", -1) == 0);
    CHECK(!dir_exists(dir_idle));

    /* Also test screen_mgr_free cleans up active screen dirs */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"free_test\"}", NULL, &out, NULL, 0) == 0);
    Arena a3; arena_init(&a3, 2048);
    Json *r3 = parse_buf(&a3, &out);
    char dir_free[PATH_MAX];
    snprintf(dir_free, sizeof(dir_free), "%s", json_str(r3, "state_dir", ""));
    CHECK(dir_exists(dir_free));

    screen_mgr_free(mgr);
    CHECK(!dir_exists(dir_free));

    arena_free(&a3);
    arena_free(&a2);
    arena_free(&a1);
    buf_free(&out);
}

static void test_user_tiles(void) {
    Buf out; buf_init(&out);

    CHECK(user_tiles_tool_exec("{bad", &out) == -1);
    CHECK(user_tiles_tool_exec("{}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"nope\"}", &out) == -1);

    /* Enforce workspace in 1..5 */
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\"}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":0}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":6}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":-1}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":2.5}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"move_window\",\"workspace\":0}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"move_window\",\"workspace\":6}", &out) == -1);

    /* Enforce safe layout identifier */
    CHECK(user_tiles_tool_exec("{\"action\":\"set_layout\"}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"set_layout\",\"layout\":\"dwindle;rm\"}", &out) == -1);

#ifdef __APPLE__
    char bin[PATH_MAX];
    const char *home = getenv("HOME");
    bool has_cua = find_in_path("cua-driver", bin, sizeof(bin));
    if (!has_cua && home) {
        snprintf(bin, sizeof(bin), "%s/.local/bin/cua-driver", home);
        has_cua = (access(bin, X_OK) == 0);
    }
    if (has_cua) {
        CHECK(user_tiles_tool_exec("{\"action\":\"list\"}", &out) == 0);
        Arena a; arena_init(&a, 8192);
        Json *res = parse_buf(&a, &out);
        CHECK(res && json_bool(res, "ok", false));
        CHECK(strcmp(json_str(res, "backend", ""), "macos") == 0);
        Json *wins = json_get(res, "windows");
        CHECK(wins && wins->kind == J_ARR);
        arena_free(&a);
    }
#endif

    buf_free(&out);
}

#ifdef __APPLE__
static void test_macos_cua_smoke(void) {
    char bin[PATH_MAX];
    const char *home = getenv("HOME");
    bool has_cua = find_in_path("cua-driver", bin, sizeof(bin));
    if (!has_cua && home) {
        snprintf(bin, sizeof(bin), "%s/.local/bin/cua-driver", home);
        has_cua = (access(bin, X_OK) == 0);
    }
    if (!has_cua) {
        printf("SKIP test_macos_cua_smoke (cua-driver not installed)\n");
        return;
    }

    ScreenMgr *mgr = screen_mgr_new();
    CHECK(mgr != NULL);
    Buf out; buf_init(&out);
    char ss[PATH_MAX] = "";

    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"mac_smoke\"}", NULL, &out, NULL, 0) == 0);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"windows\",\"screen_id\":\"mac_smoke\"}", NULL, &out, NULL, 0) == 0);
    Arena a1; arena_init(&a1, 8192);
    Json *rw = parse_buf(&a1, &out);
    CHECK(rw && json_bool(rw, "ok", false));
    Json *warr = json_get(rw, "windows");
    CHECK(warr && warr->kind == J_ARR);

    /* screenshot before launch falls back cleanly to list_windows */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"screenshot\",\"screen_id\":\"mac_smoke\"}", NULL, &out, ss, sizeof(ss)) == 0);
    Arena a2; arena_init(&a2, 4096);
    Json *rs = parse_buf(&a2, &out);
    CHECK(rs && json_bool(rs, "ok", false));

    /* action requiring target pid errors cleanly when no app launched */
    CHECK(screen_tool_exec(mgr, "{\"action\":\"click\",\"screen_id\":\"mac_smoke\",\"x\":10,\"y\":10}", NULL, &out, NULL, 0) == -1);

    arena_free(&a2);
    arena_free(&a1);
    buf_free(&out);
    screen_mgr_free(mgr);
}
#endif

int main(void) {
    ScreenMgr *mgr = screen_mgr_new();
    CHECK(mgr != NULL);
    test_validation_errors(mgr);
    screen_mgr_free(mgr);

    test_lifecycle_and_crud();
    test_watchdog_expiry();
    test_user_tiles();
#ifdef __APPLE__
    test_macos_cua_smoke();
#endif

    printf("test_screen: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
