#include "bs_agent.h"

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
    if (!s || !s[0] || strlen(s) > max_len) return false;
    for (size_t i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!(isalnum(c) || c == '_' || c == '-')) return false;
    }
    return true;
}

static void rm_tree_under_root(const char *path) {
    struct stat st;
    if (!path || !path[0] || lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { (void)unlink(path); return; }
    DIR *dp = opendir(path);
    if (dp) {
        for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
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

const char *screen_json_str_any(const Json *obj, const char *k1, const char *k2, const char *def) {
    const char *v = json_str(obj, k1, NULL);
    if (v && v[0]) return v;
    if (k2) { v = json_str(obj, k2, NULL); if (v && v[0]) return v; }
    return def;
}

bool screen_json_has_num(const Json *obj, const char *key, double *out_val) {
    Json *v = json_get(obj, key);
    if (!v || v->kind != J_NUM) return false;
    if (out_val) *out_val = v->u.num;
    return true;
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
    for (char *p = buf; *p && count < max_tokens; ) {
        char *plus = strchr(p, '+');
        if (plus) *plus = '\0';
        trim_ascii(p);
        if (p[0]) snprintf(tokens[count++], 32, "%s", p);
        if (!plus) break;
        p = plus + 1;
    }
    return count;
}

static bool screen_parse_args(const char *args_json, Arena *a, Buf *out, Json **out_args, const char **out_action) {
    char jerr[128] = "";
    const char *js = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(a, js, strlen(js), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) {
        screen_json_err(out, "invalid JSON: %s", jerr[0] ? jerr : "object expected");
        return false;
    }
    const char *action = json_str(args, "action", NULL);
    if (!action || !action[0]) { screen_json_err(out, "missing required field: action"); return false; }
    *out_args = args; *out_action = action;
    return true;
}

static void screen_session_teardown(ScreenSession *s) {
    if (!s) return;
#ifdef __linux__
    screen_linux_teardown(s);
#endif
#ifdef __APPLE__
    screen_macos_teardown(s);
#endif
    screen_rm_state_dir(s->state_dir);
    free(s);
}

static ScreenSession *mgr_find_locked(ScreenMgr *mgr, const char *id) {
    for (size_t i = 0; i < mgr->n_screens; i++) if (!strcmp(mgr->screens[i]->id, id)) return mgr->screens[i];
    return NULL;
}

static ScreenSession *mgr_resolve_target_locked(ScreenMgr *mgr, const Json *args, Buf *out) {
    const char *sid = json_str(args, "screen_id", NULL);
    if (sid && sid[0]) {
        if (!screen_valid_ident(sid, 48)) { screen_json_err(out, "invalid screen_id"); return NULL; }
        ScreenSession *s = mgr_find_locked(mgr, sid);
        if (!s || s->closing) { screen_json_err(out, s ? "screen '%s' is closing" : "screen '%s' not found", sid); return NULL; }
        return s;
    }
    if (mgr->n_screens == 1 && !mgr->screens[0]->closing) return mgr->screens[0];
    screen_json_err(out, mgr->n_screens == 0 ? "no active screens; call action='create' first" : "screen_id is required when multiple screens exist");
    return NULL;
}

static void mgr_remove_ptr_locked(ScreenMgr *mgr, const ScreenSession *s) {
    for (size_t i = 0; i < mgr->n_screens; i++) if (mgr->screens[i] == s) {
        memmove(&mgr->screens[i], &mgr->screens[i + 1], (--mgr->n_screens - i) * sizeof(mgr->screens[0]));
        return;
    }
}

static void *watchdog_main(void *arg) {
    ScreenMgr *mgr = (ScreenMgr *)arg;
    pthread_mutex_lock(&mgr->mu);
    while (!mgr->stopping) {
        struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_sec += 1;
        (void)pthread_cond_timedwait(&mgr->stop_cond, &mgr->mu, &ts);
        if (mgr->stopping) break;
        uint64_t now = now_ms();
        ScreenSession *expired[64]; size_t n_exp = 0;
        for (size_t i = 0; i < mgr->n_screens && n_exp < 64; i++) {
            ScreenSession *s = mgr->screens[i];
            if (s->closing || s->in_flight > 0) continue;
            uint64_t im = (uint64_t)s->idle_timeout_sec * 1000ULL, lm = (uint64_t)s->max_lifetime_sec * 1000ULL;
            if ((im > 0 && now >= s->last_used_ms && now - s->last_used_ms > im) ||
                (lm > 0 && now >= s->created_ms && now - s->created_ms > lm)) { s->closing = true; expired[n_exp++] = s; }
        }
        for (size_t i = 0; i < n_exp; i++) mgr_remove_ptr_locked(mgr, expired[i]);
        if (n_exp > 0) {
            pthread_mutex_unlock(&mgr->mu);
            for (size_t i = 0; i < n_exp; i++) screen_session_teardown(expired[i]);
            pthread_mutex_lock(&mgr->mu);
        }
    }
    pthread_mutex_unlock(&mgr->mu);
    return NULL;
}

ScreenMgr *screen_mgr_new(void) {
    ScreenMgr *mgr = (ScreenMgr *)calloc(1, sizeof(*mgr));
    if (!mgr) return NULL;
    if (pthread_mutex_init(&mgr->mu, NULL) != 0) { free(mgr); return NULL; }
    if (pthread_cond_init(&mgr->stop_cond, NULL) != 0 || pthread_cond_init(&mgr->state_cond, NULL) != 0) {
        pthread_cond_destroy(&mgr->stop_cond); pthread_mutex_destroy(&mgr->mu); free(mgr); return NULL;
    }
    mgr->next_seq = 1;
    if (pthread_create(&mgr->watchdog, NULL, watchdog_main, mgr) == 0) mgr->watchdog_started = true;
    return mgr;
}

static void mgr_wait_all_idle_locked(ScreenMgr *mgr) {
    for (size_t i = 0; i < mgr->n_screens; i++) mgr->screens[i]->closing = true;
    for (;;) {
        bool busy = false;
        for (size_t i = 0; i < mgr->n_screens; i++) if (mgr->screens[i]->in_flight > 0) { busy = true; break; }
        if (!busy) break;
        pthread_cond_wait(&mgr->state_cond, &mgr->mu);
    }
}

void screen_mgr_free(ScreenMgr *mgr) {
    if (!mgr) return;
    pthread_mutex_lock(&mgr->mu);
    mgr->stopping = true;
    pthread_cond_broadcast(&mgr->stop_cond);
    pthread_mutex_unlock(&mgr->mu);
    if (mgr->watchdog_started) { pthread_join(mgr->watchdog, NULL); mgr->watchdog_started = false; }
    pthread_mutex_lock(&mgr->mu);
    mgr_wait_all_idle_locked(mgr);
    ScreenSession **rem = mgr->screens; size_t n_rem = mgr->n_screens;
    mgr->screens = NULL; mgr->n_screens = mgr->cap_screens = 0;
    pthread_mutex_unlock(&mgr->mu);
    for (size_t i = 0; i < n_rem; i++) screen_session_teardown(rem[i]);
    free(rem);
    pthread_cond_destroy(&mgr->state_cond); pthread_cond_destroy(&mgr->stop_cond);
    pthread_mutex_destroy(&mgr->mu); free(mgr);
}

static void screen_add_meta_fields(Arena *a, Json *obj, const ScreenSession *s) {
    json_obj_set(a, obj, "screen_id", json_new_str(a, s->id));
    json_obj_set(a, obj, "width", json_new_num(a, (double)s->width));
    json_obj_set(a, obj, "height", json_new_num(a, (double)s->height));
    json_obj_set(a, obj, "idle_timeout_sec", json_new_num(a, (double)s->idle_timeout_sec));
    json_obj_set(a, obj, "max_lifetime_sec", json_new_num(a, (double)s->max_lifetime_sec));
    json_obj_set(a, obj, "state_dir", json_new_str(a, s->state_dir));
#ifdef __linux__
    json_obj_set(a, obj, "wayland_display", json_new_str(a, s->wayland_display));
    json_obj_set(a, obj, "sway_pid", json_new_num(a, (double)s->sway_pid));
#endif
}

static int action_create(ScreenMgr *mgr, Arena *a, const Json *args, const char *cwd, Buf *out) {
    int width = (int)json_i64(args, "width", SCREEN_DEF_WIDTH);
    int height = (int)json_i64(args, "height", SCREEN_DEF_HEIGHT);
    int idle_sec = (int)json_i64(args, "idle_timeout_sec", SCREEN_DEF_IDLE_SEC);
    int max_life_sec = (int)json_i64(args, "max_lifetime_sec", SCREEN_DEF_MAX_LIFE_SEC);
    if (width < 64 || width > 7680 || height < 64 || height > 4320)
        return screen_json_err(out, "invalid screen dimensions %dx%d", width, height);
    if (idle_sec < 1) idle_sec = 1;
    if (max_life_sec < 1) max_life_sec = 1;
    const char *req_id = json_str(args, "screen_id", NULL);
    if (req_id && req_id[0] && !screen_valid_ident(req_id, 48))
        return screen_json_err(out, "invalid screen_id '%s'", req_id);

    ScreenSession *s = (ScreenSession *)calloc(1, sizeof(*s));
    if (!s) return screen_json_err(out, "oom");
    s->width = width; s->height = height; s->idle_timeout_sec = idle_sec; s->max_lifetime_sec = max_life_sec;
    s->created_ms = s->last_used_ms = now_ms();

    pthread_mutex_lock(&mgr->mu);
    if (req_id && req_id[0]) {
        if (mgr_find_locked(mgr, req_id)) { pthread_mutex_unlock(&mgr->mu); free(s); return screen_json_err(out, "screen_id '%s' already exists", req_id); }
        snprintf(s->id, sizeof(s->id), "%s", req_id);
    } else {
        do { snprintf(s->id, sizeof(s->id), "screen_%llu", (unsigned long long)mgr->next_seq++); } while (mgr_find_locked(mgr, s->id));
    }
    pthread_mutex_unlock(&mgr->mu);

    if (ensure_dir_p(SCREEN_ROOT_DIR, 0700) != 0) { free(s); return screen_json_err(out, "failed to create %s", SCREEN_ROOT_DIR); }
    snprintf(s->state_dir, sizeof(s->state_dir), "%s/%d-%s", SCREEN_ROOT_DIR, (int)getpid(), s->id);
    if (ensure_dir_p(s->state_dir, 0700) != 0) { free(s); return screen_json_err(out, "failed to create state_dir"); }

#ifdef __linux__
    if (screen_linux_create(s, out) != 0) { screen_session_teardown(s); return -1; }
#elif defined(__APPLE__)
    if (screen_macos_create(s, args, cwd, out) != 0) { screen_session_teardown(s); return -1; }
#else
    (void)cwd;
#endif

    pthread_mutex_lock(&mgr->mu);
    bool dup = mgr_find_locked(mgr, s->id) != NULL;
    if (!dup && mgr->n_screens == mgr->cap_screens) {
        size_t ncap = mgr->cap_screens ? mgr->cap_screens * 2 : 8;
        ScreenSession **arr = (ScreenSession **)realloc(mgr->screens, ncap * sizeof(*arr));
        if (arr) { mgr->screens = arr; mgr->cap_screens = ncap; } else dup = true;
    }
    if (!dup) mgr->screens[mgr->n_screens++] = s;
    pthread_mutex_unlock(&mgr->mu);
    if (dup) { screen_session_teardown(s); return screen_json_err(out, "failed to register screen"); }

    Json *res = json_new_obj(a);
    json_obj_set(a, res, "ok", json_new_bool(a, true));
    screen_add_meta_fields(a, res, s);
#ifdef __APPLE__
    json_obj_set(a, res, "cua_driver", json_new_bool(a, s->cua_available));
#endif
    buf_clear(out); json_write(out, res);
    return 0;
}

static int action_list(ScreenMgr *mgr, Arena *a, Buf *out) {
    Json *arr = json_new_arr(a);
    pthread_mutex_lock(&mgr->mu);
    for (size_t i = 0; i < mgr->n_screens; i++) {
        const ScreenSession *s = mgr->screens[i];
        if (s->closing) continue;
        Json *it = json_new_obj(a);
        screen_add_meta_fields(a, it, s);
        json_obj_set(a, it, "created_ms", json_new_num(a, (double)s->created_ms));
        json_obj_set(a, it, "last_used_ms", json_new_num(a, (double)s->last_used_ms));
#ifdef __APPLE__
        json_obj_set(a, it, "pid", json_new_num(a, (double)s->target_pid));
        json_obj_set(a, it, "window_id", json_new_num(a, (double)s->target_window_id));
        json_obj_set(a, it, "app", json_new_str(a, s->target_app));
#endif
        json_arr_push(a, arr, it);
    }
    pthread_mutex_unlock(&mgr->mu);
    Json *res = json_new_obj(a);
    json_obj_set(a, res, "ok", json_new_bool(a, true));
    json_obj_set(a, res, "count", json_new_num(a, (double)arr->u.arr.len));
    json_obj_set(a, res, "screens", arr);
    buf_clear(out); json_write(out, res);
    return 0;
}

static int action_close(ScreenMgr *mgr, const Json *args, Buf *out) {
    const char *sid = json_str(args, "screen_id", NULL);
    if (!sid || !sid[0]) return screen_json_err(out, "close requires screen_id (or 'all')");
    if (!strcmp(sid, "all")) {
        ScreenSession **tc = NULL; size_t nc = 0;
        pthread_mutex_lock(&mgr->mu);
        if (mgr->n_screens > 0) {
            tc = (ScreenSession **)malloc(mgr->n_screens * sizeof(*tc));
            if (!tc) { pthread_mutex_unlock(&mgr->mu); return screen_json_err(out, "oom"); }
            mgr_wait_all_idle_locked(mgr); nc = mgr->n_screens;
            memcpy(tc, mgr->screens, nc * sizeof(*tc)); mgr->n_screens = 0;
        }
        pthread_mutex_unlock(&mgr->mu);
        for (size_t i = 0; i < nc; i++) screen_session_teardown(tc[i]);
        free(tc); buf_clear(out); buf_printf(out, "{\"ok\":true,\"closed\":\"all\",\"count\":%zu}", nc);
        return 0;
    }
    if (!screen_valid_ident(sid, 48)) return screen_json_err(out, "invalid screen_id");
    pthread_mutex_lock(&mgr->mu);
    ScreenSession *s = mgr_find_locked(mgr, sid);
    if (!s || s->closing) { pthread_mutex_unlock(&mgr->mu); return screen_json_err(out, "screen '%s' not found", sid); }
    s->closing = true;
    while (s->in_flight > 0) pthread_cond_wait(&mgr->state_cond, &mgr->mu);
    mgr_remove_ptr_locked(mgr, s); pthread_mutex_unlock(&mgr->mu);
    screen_session_teardown(s); buf_clear(out); buf_printf(out, "{\"ok\":true,\"closed\":\"%s\"}", sid);
    return 0;
}

int screen_tool_exec(ScreenMgr *mgr, const char *args_json, const char *cwd,
                     Buf *out, char *out_screenshot_path, size_t ss_cap) {
    if (out_screenshot_path && ss_cap > 0) out_screenshot_path[0] = '\0';
    if (!out) return -1;
    buf_clear(out);
    if (!mgr) return screen_json_err(out, "screen manager not initialized");
    Arena a; arena_init(&a, 4096);
    Json *args = NULL; const char *action = NULL;
    int rc = -1;
    if (!screen_parse_args(args_json, &a, out, &args, &action)) { arena_free(&a); return -1; }
    if (!strcmp(action, "create")) rc = action_create(mgr, &a, args, cwd, out);
    else if (!strcmp(action, "list")) rc = action_list(mgr, &a, out);
    else if (!strcmp(action, "close")) rc = action_close(mgr, args, out);
    else {
        pthread_mutex_lock(&mgr->mu);
        ScreenSession *s = mgr_resolve_target_locked(mgr, args, out);
        if (!s) { pthread_mutex_unlock(&mgr->mu); arena_free(&a); return -1; }
        s->in_flight++; s->last_used_ms = now_ms();
        pthread_mutex_unlock(&mgr->mu);
#ifdef __linux__
        rc = screen_linux_action(mgr, s, action, args, cwd, out, out_screenshot_path, ss_cap);
#elif defined(__APPLE__)
        rc = screen_macos_action(mgr, s, action, args, out, out_screenshot_path, ss_cap);
#else
        rc = screen_json_err(out, "screen tool unsupported on this platform");
#endif
        pthread_mutex_lock(&mgr->mu);
        s->last_used_ms = now_ms();
        if (--s->in_flight == 0) pthread_cond_broadcast(&mgr->state_cond);
        pthread_mutex_unlock(&mgr->mu);
    }
    arena_free(&a);
    return rc;
}

#ifdef __linux__
static int tiles_run_hypr(char *const argv[], const char *what, Buf *out) {
    Buf cmd_out; buf_init(&cmd_out);
    int code = -1, rc = bs_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, 4U * 1024U * 1024U, &cmd_out, &code);
    if (rc != 0 || code != 0) screen_json_err(out, "hyprctl %s failed: %s", what, cmd_out.data ? cmd_out.data : "");
    buf_free(&cmd_out);
    return (rc == 0 && code == 0) ? 0 : -1;
}

static int tiles_linux(Arena *a, const char *action, const Json *args, int64_t ws, const char *layout, Buf *out) {
    char hypr[PATH_MAX], disp[128];
    if (!find_in_path("hyprctl", hypr, sizeof(hypr))) return screen_json_err(out, "hyprctl not found in PATH");
    if (!strcmp(action, "list")) {
        Buf wo, co; buf_init(&wo); buf_init(&co);
        char *wa[] = { hypr, "workspaces", "-j", NULL }, *ca[] = { hypr, "clients", "-j", NULL };
        int c1 = -1, c2 = -1;
        if (bs_run_argv(wa, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, 4U*1024U*1024U, &wo, &c1) != 0 || c1 != 0 ||
            bs_run_argv(ca, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, 4U*1024U*1024U, &co, &c2) != 0 || c2 != 0) {
            screen_json_err(out, "hyprctl query failed: %s %s", wo.data ? wo.data : "", co.data ? co.data : "");
            buf_free(&wo); buf_free(&co); return -1;
        }
        Json *wj = json_parse(a, wo.data ? wo.data : "[]", wo.len, NULL, 0);
        Json *cj = json_parse(a, co.data ? co.data : "[]", co.len, NULL, 0);
        buf_free(&wo); buf_free(&co);
        Json *res = json_new_obj(a);
        json_obj_set(a, res, "ok", json_new_bool(a, true)); json_obj_set(a, res, "backend", json_new_str(a, "hyprland"));
        json_obj_set(a, res, "workspaces", wj ? wj : json_new_arr(a)); json_obj_set(a, res, "clients", cj ? cj : json_new_arr(a));
        json_write(out, res); return 0;
    }
    if (!strcmp(action, "focus_workspace")) {
        snprintf(disp, sizeof(disp), "o.workspaces.focus(%lld)", (long long)ws);
        char *av[] = { hypr, "dispatch", disp, NULL };
        if (tiles_run_hypr(av, action, out) != 0) return -1;
    } else if (!strcmp(action, "move_window")) {
        const char *addr = screen_json_str_any(args, "address", "window", NULL);
        if (addr && addr[0]) {
            if (!screen_valid_ident(addr, 64)) return screen_json_err(out, "invalid window address");
            snprintf(disp, sizeof(disp), "%lld,address:%s", (long long)ws, addr);
            char *av[] = { hypr, "dispatch", "movetoworkspace", disp, NULL };
            if (tiles_run_hypr(av, action, out) != 0) return -1;
        } else {
            Buf co; buf_init(&co); int code = -1;
            snprintf(disp, sizeof(disp), "o.workspaces.move_to(%lld)", (long long)ws);
            char *av[] = { hypr, "dispatch", disp, NULL };
            int rc = bs_run_argv(av, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, 4U*1024U*1024U, &co, &code); buf_free(&co);
            if (rc != 0 || code != 0) {
                snprintf(disp, sizeof(disp), "%lld", (long long)ws);
                char *fb[] = { hypr, "dispatch", "movetoworkspace", disp, NULL };
                if (tiles_run_hypr(fb, action, out) != 0) return -1;
            }
        }
    } else {
        char *av[] = { hypr, "keyword", "general:layout", (char *)layout, NULL };
        if (tiles_run_hypr(av, action, out) != 0) return -1;
        buf_printf(out, "{\"ok\":true,\"backend\":\"hyprland\",\"action\":\"set_layout\",\"layout\":\"%s\"}", layout);
        return 0;
    }
    buf_printf(out, "{\"ok\":true,\"backend\":\"hyprland\",\"action\":\"%s\",\"workspace\":%lld}", action, (long long)ws);
    return 0;
}
#endif

#ifdef __APPLE__
static int tiles_macos(Arena *a, const char *action, const Json *args, int64_t ws, const char *layout, Buf *out) {
    (void)layout;
    if (!strcmp(action, "list")) {
        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("list_windows", json_new_obj(a), NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) { buf_free(&raw); return -1; }
        Json *parsed = json_parse(a, raw.data ? raw.data : "", raw.len, NULL, 0); buf_free(&raw);
        Json *wins = parsed ? json_get(parsed, "windows") : NULL, *res = json_new_obj(a);
        json_obj_set(a, res, "ok", json_new_bool(a, true)); json_obj_set(a, res, "backend", json_new_str(a, "macos"));
        json_obj_set(a, res, "windows", wins ? wins : json_new_arr(a)); json_write(out, res); return 0;
    }
    pid_t pid = (pid_t)json_i64(args, "pid", 0);
    if (pid > 0 && (!strcmp(action, "focus_workspace") || !strcmp(action, "move_window"))) {
        Json *p = json_new_obj(a); json_obj_set(a, p, "pid", json_new_num(a, (double)pid));
        Buf raw; buf_init(&raw);
        int rc = screen_macos_cua_call("bring_to_front", p, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out); buf_free(&raw);
        if (rc != 0) return -1;
        buf_printf(out, "{\"ok\":true,\"backend\":\"macos\",\"action\":\"%s\",\"workspace\":%lld,\"pid\":%d}", action, (long long)ws, (int)pid);
        return 0;
    }
    if (!strcmp(action, "focus_workspace")) {
        const char *app = screen_json_str_any(args, "app", "name", NULL); char script[160];
        if (app && app[0]) {
            if (!screen_valid_ident(app, 64)) return screen_json_err(out, "invalid app name");
            snprintf(script, sizeof(script), "tell application \"%s\" to activate", app);
        } else {
            static const int kc[5] = { 18, 19, 20, 21, 23 };
            snprintf(script, sizeof(script), "tell application \"System Events\" to key code %d using control down", kc[ws - 1]);
        }
        char *av[] = { "osascript", "-e", script, NULL }; Buf co; buf_init(&co); int code = -1;
        int rc = bs_run_argv(av, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, 4U*1024U*1024U, &co, &code);
        if (rc != 0 || code != 0) screen_json_err(out, "osascript focus failed: %s", co.data ? co.data : "");
        buf_free(&co);
        if (rc != 0 || code != 0) return -1;
        buf_printf(out, "{\"ok\":true,\"backend\":\"macos\",\"action\":\"focus_workspace\",\"workspace\":%lld}", (long long)ws);
        return 0;
    }
    return screen_json_err(out, !strcmp(action, "move_window") ? "move_window on macOS requires explicit pid" : "set_layout is only supported on Hyprland/Linux");
}
#endif

int user_tiles_tool_exec(const char *args_json, Buf *out) {
    if (!out) return -1;
    buf_clear(out); Arena a; arena_init(&a, 4096); Json *args = NULL; const char *action = NULL;
    if (!screen_parse_args(args_json, &a, out, &args, &action)) { arena_free(&a); return -1; }
    if (strcmp(action, "list") && strcmp(action, "focus_workspace") && strcmp(action, "move_window") && strcmp(action, "set_layout")) {
        screen_json_err(out, "unknown user_tiles action '%s'", action); arena_free(&a); return -1;
    }
    int64_t ws = 0; const char *layout = NULL;
    if (!strcmp(action, "focus_workspace") || !strcmp(action, "move_window")) {
        Json *wsj = json_get(args, "workspace");
        if (!wsj || wsj->kind != J_NUM || (double)(ws = (int64_t)wsj->u.num) != wsj->u.num || ws < 1 || ws > 5) {
            screen_json_err(out, "%s requires integer workspace in 1..5", action); arena_free(&a); return -1;
        }
    } else if (!strcmp(action, "set_layout")) {
        layout = json_str(args, "layout", NULL);
        if (!screen_valid_ident(layout, 32)) { screen_json_err(out, "set_layout requires valid layout identifier"); arena_free(&a); return -1; }
    }
#ifdef __linux__
    int rc = tiles_linux(&a, action, args, ws, layout, out);
#elif defined(__APPLE__)
    int rc = tiles_macos(&a, action, args, ws, layout, out);
#else
    int rc = screen_json_err(out, "user_tiles unsupported on this platform");
#endif
    arena_free(&a); return rc;
}
