#include "screen_int.h"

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
    for (size_t i = 0; i < mgr->n_screens; i++) {
        if (strcmp(mgr->screens[i]->id, id) == 0) return mgr->screens[i];
    }
    return NULL;
}

static ScreenSession *mgr_resolve_target_locked(ScreenMgr *mgr, const Json *args, Buf *out) {
    const char *sid = json_str(args, "screen_id", NULL);
    if (sid && sid[0]) {
        if (!screen_valid_ident(sid, 48)) { screen_json_err(out, "invalid screen_id"); return NULL; }
        ScreenSession *s = mgr_find_locked(mgr, sid);
        if (!s) { screen_json_err(out, "screen '%s' not found", sid); return NULL; }
        if (s->closing) { screen_json_err(out, "screen '%s' is closing", sid); return NULL; }
        return s;
    }
    if (mgr->n_screens == 1 && !mgr->screens[0]->closing) return mgr->screens[0];
    if (mgr->n_screens == 0) screen_json_err(out, "no active screens; call action='create' first");
    else screen_json_err(out, "screen_id is required when multiple screens exist");
    return NULL;
}

static void mgr_remove_ptr_locked(ScreenMgr *mgr, const ScreenSession *s) {
    for (size_t i = 0; i < mgr->n_screens; i++) {
        if (mgr->screens[i] == s) {
            memmove(&mgr->screens[i], &mgr->screens[i + 1],
                    (mgr->n_screens - i - 1) * sizeof(mgr->screens[0]));
            mgr->n_screens--;
            return;
        }
    }
}

static void *watchdog_main(void *arg) {
    ScreenMgr *mgr = (ScreenMgr *)arg;
    pthread_mutex_lock(&mgr->mu);
    while (!mgr->stopping) {
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 1;
        (void)pthread_cond_timedwait(&mgr->stop_cond, &mgr->mu, &ts);
        if (mgr->stopping) break;

        uint64_t now = now_ms();
        ScreenSession *expired[64];
        size_t n_exp = 0;
        for (size_t i = 0; i < mgr->n_screens && n_exp < 64; i++) {
            ScreenSession *s = mgr->screens[i];
            if (s->closing || s->in_flight > 0) continue;
            uint64_t idle_ms = (uint64_t)s->idle_timeout_sec * 1000ULL;
            uint64_t life_ms = (uint64_t)s->max_lifetime_sec * 1000ULL;
            if ((idle_ms > 0 && now >= s->last_used_ms && (now - s->last_used_ms) > idle_ms) ||
                (life_ms > 0 && now >= s->created_ms && (now - s->created_ms) > life_ms)) {
                s->closing = true;
                expired[n_exp++] = s;
            }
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
    if (pthread_cond_init(&mgr->stop_cond, NULL) != 0) {
        pthread_mutex_destroy(&mgr->mu); free(mgr); return NULL;
    }
    if (pthread_cond_init(&mgr->state_cond, NULL) != 0) {
        pthread_cond_destroy(&mgr->stop_cond); pthread_mutex_destroy(&mgr->mu);
        free(mgr); return NULL;
    }
    mgr->next_seq = 1;
    if (pthread_create(&mgr->watchdog, NULL, watchdog_main, mgr) == 0) {
        mgr->watchdog_started = true;
    }
    return mgr;
}

void screen_mgr_free(ScreenMgr *mgr) {
    if (!mgr) return;
    pthread_mutex_lock(&mgr->mu);
    mgr->stopping = true;
    pthread_cond_broadcast(&mgr->stop_cond);
    pthread_mutex_unlock(&mgr->mu);

    if (mgr->watchdog_started) {
        pthread_join(mgr->watchdog, NULL);
        mgr->watchdog_started = false;
    }

    pthread_mutex_lock(&mgr->mu);
    for (size_t i = 0; i < mgr->n_screens; i++) mgr->screens[i]->closing = true;
    for (;;) {
        bool busy = false;
        for (size_t i = 0; i < mgr->n_screens; i++) {
            if (mgr->screens[i]->in_flight > 0) { busy = true; break; }
        }
        if (!busy) break;
        pthread_cond_wait(&mgr->state_cond, &mgr->mu);
    }
    ScreenSession **rem = mgr->screens;
    size_t n_rem = mgr->n_screens;
    mgr->screens = NULL;
    mgr->n_screens = 0;
    mgr->cap_screens = 0;
    pthread_mutex_unlock(&mgr->mu);

    for (size_t i = 0; i < n_rem; i++) screen_session_teardown(rem[i]);
    free(rem);
    pthread_cond_destroy(&mgr->state_cond);
    pthread_cond_destroy(&mgr->stop_cond);
    pthread_mutex_destroy(&mgr->mu);
    free(mgr);
}

static int action_create(ScreenMgr *mgr, const Json *args, const char *cwd, Buf *out) {
    int width = (int)json_i64(args, "width", SCREEN_DEF_WIDTH);
    int height = (int)json_i64(args, "height", SCREEN_DEF_HEIGHT);
    int idle_sec = (int)json_i64(args, "idle_timeout_sec", SCREEN_DEF_IDLE_SEC);
    int max_life_sec = (int)json_i64(args, "max_lifetime_sec", SCREEN_DEF_MAX_LIFE_SEC);

    if (width < 64 || width > 7680 || height < 64 || height > 4320) {
        return screen_json_err(out, "invalid screen dimensions %dx%d", width, height);
    }
    if (idle_sec < 1) idle_sec = 1;
    if (max_life_sec < 1) max_life_sec = 1;

    const char *req_id = json_str(args, "screen_id", NULL);
    if (req_id && req_id[0] && !screen_valid_ident(req_id, 48)) {
        return screen_json_err(out, "invalid screen_id '%s'", req_id);
    }

    ScreenSession *s = (ScreenSession *)calloc(1, sizeof(*s));
    if (!s) return screen_json_err(out, "oom");
    s->width = width;
    s->height = height;
    s->idle_timeout_sec = idle_sec;
    s->max_lifetime_sec = max_life_sec;
    s->created_ms = now_ms();
    s->last_used_ms = s->created_ms;

    pthread_mutex_lock(&mgr->mu);
    if (req_id && req_id[0]) {
        if (mgr_find_locked(mgr, req_id) != NULL) {
            pthread_mutex_unlock(&mgr->mu); free(s);
            return screen_json_err(out, "screen_id '%s' already exists", req_id);
        }
        snprintf(s->id, sizeof(s->id), "%s", req_id);
    } else {
        do {
            snprintf(s->id, sizeof(s->id), "screen_%llu", (unsigned long long)mgr->next_seq++);
        } while (mgr_find_locked(mgr, s->id) != NULL);
    }
    pthread_mutex_unlock(&mgr->mu);

    if (ensure_dir_p(SCREEN_ROOT_DIR, 0700) != 0) {
        free(s); return screen_json_err(out, "failed to create %s", SCREEN_ROOT_DIR);
    }
    snprintf(s->state_dir, sizeof(s->state_dir), "%s/%d-%s", SCREEN_ROOT_DIR, (int)getpid(), s->id);
    if (ensure_dir_p(s->state_dir, 0700) != 0) {
        free(s); return screen_json_err(out, "failed to create state_dir");
    }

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
        if (arr) { mgr->screens = arr; mgr->cap_screens = ncap; }
        else dup = true;
    }
    if (!dup) mgr->screens[mgr->n_screens++] = s;
    pthread_mutex_unlock(&mgr->mu);
    if (dup) { screen_session_teardown(s); return screen_json_err(out, "failed to register screen"); }

    Arena a; arena_init(&a, 2048);
    Json *res = json_new_obj(&a);
    json_obj_set(&a, res, "ok", json_new_bool(&a, true));
    json_obj_set(&a, res, "screen_id", json_new_str(&a, s->id));
    json_obj_set(&a, res, "width", json_new_num(&a, (double)s->width));
    json_obj_set(&a, res, "height", json_new_num(&a, (double)s->height));
    json_obj_set(&a, res, "idle_timeout_sec", json_new_num(&a, (double)s->idle_timeout_sec));
    json_obj_set(&a, res, "max_lifetime_sec", json_new_num(&a, (double)s->max_lifetime_sec));
    json_obj_set(&a, res, "state_dir", json_new_str(&a, s->state_dir));
#ifdef __linux__
    json_obj_set(&a, res, "wayland_display", json_new_str(&a, s->wayland_display));
    json_obj_set(&a, res, "sway_pid", json_new_num(&a, (double)s->sway_pid));
#endif
#ifdef __APPLE__
    json_obj_set(&a, res, "cua_driver", json_new_bool(&a, s->cua_available));
#endif
    buf_clear(out); json_write(out, res);
    arena_free(&a);
    return 0;
}

static int action_list(ScreenMgr *mgr, Buf *out) {
    Arena a; arena_init(&a, 4096);
    Json *arr = json_new_arr(&a);
    pthread_mutex_lock(&mgr->mu);
    for (size_t i = 0; i < mgr->n_screens; i++) {
        const ScreenSession *s = mgr->screens[i];
        if (s->closing) continue;
        Json *it = json_new_obj(&a);
        json_obj_set(&a, it, "screen_id", json_new_str(&a, s->id));
        json_obj_set(&a, it, "width", json_new_num(&a, (double)s->width));
        json_obj_set(&a, it, "height", json_new_num(&a, (double)s->height));
        json_obj_set(&a, it, "idle_timeout_sec", json_new_num(&a, (double)s->idle_timeout_sec));
        json_obj_set(&a, it, "max_lifetime_sec", json_new_num(&a, (double)s->max_lifetime_sec));
        json_obj_set(&a, it, "created_ms", json_new_num(&a, (double)s->created_ms));
        json_obj_set(&a, it, "last_used_ms", json_new_num(&a, (double)s->last_used_ms));
        json_obj_set(&a, it, "state_dir", json_new_str(&a, s->state_dir));
#ifdef __linux__
        json_obj_set(&a, it, "wayland_display", json_new_str(&a, s->wayland_display));
        json_obj_set(&a, it, "sway_pid", json_new_num(&a, (double)s->sway_pid));
#endif
#ifdef __APPLE__
        json_obj_set(&a, it, "pid", json_new_num(&a, (double)s->target_pid));
        json_obj_set(&a, it, "window_id", json_new_num(&a, (double)s->target_window_id));
        json_obj_set(&a, it, "app", json_new_str(&a, s->target_app));
#endif
        json_arr_push(&a, arr, it);
    }
    pthread_mutex_unlock(&mgr->mu);

    Json *res = json_new_obj(&a);
    json_obj_set(&a, res, "ok", json_new_bool(&a, true));
    json_obj_set(&a, res, "count", json_new_num(&a, (double)arr->u.arr.len));
    json_obj_set(&a, res, "screens", arr);
    buf_clear(out); json_write(out, res);
    arena_free(&a);
    return 0;
}

static int action_close(ScreenMgr *mgr, const Json *args, Buf *out) {
    const char *sid = json_str(args, "screen_id", NULL);
    if (!sid || !sid[0]) return screen_json_err(out, "close requires screen_id (or 'all')");

    if (strcmp(sid, "all") == 0) {
        ScreenSession **to_close = NULL;
        size_t n_closed = 0;
        pthread_mutex_lock(&mgr->mu);
        if (mgr->n_screens > 0) {
            to_close = (ScreenSession **)malloc(mgr->n_screens * sizeof(*to_close));
            if (!to_close) { pthread_mutex_unlock(&mgr->mu); return screen_json_err(out, "oom"); }
            for (size_t i = 0; i < mgr->n_screens; i++) mgr->screens[i]->closing = true;
            for (;;) {
                bool busy = false;
                for (size_t i = 0; i < mgr->n_screens; i++) {
                    if (mgr->screens[i]->in_flight > 0) { busy = true; break; }
                }
                if (!busy) break;
                pthread_cond_wait(&mgr->state_cond, &mgr->mu);
            }
            n_closed = mgr->n_screens;
            memcpy(to_close, mgr->screens, n_closed * sizeof(*to_close));
            mgr->n_screens = 0;
        }
        pthread_mutex_unlock(&mgr->mu);
        for (size_t i = 0; i < n_closed; i++) screen_session_teardown(to_close[i]);
        free(to_close);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"closed\":\"all\",\"count\":%zu}", n_closed);
        return 0;
    }

    if (!screen_valid_ident(sid, 48)) return screen_json_err(out, "invalid screen_id");
    pthread_mutex_lock(&mgr->mu);
    ScreenSession *s = mgr_find_locked(mgr, sid);
    if (!s || s->closing) {
        pthread_mutex_unlock(&mgr->mu);
        return screen_json_err(out, "screen '%s' not found", sid);
    }
    s->closing = true;
    while (s->in_flight > 0) pthread_cond_wait(&mgr->state_cond, &mgr->mu);
    mgr_remove_ptr_locked(mgr, s);
    pthread_mutex_unlock(&mgr->mu);

    screen_session_teardown(s);
    buf_clear(out);
    buf_printf(out, "{\"ok\":true,\"closed\":\"%s\"}", sid);
    return 0;
}

int screen_tool_exec(ScreenMgr *mgr, const char *args_json, const char *cwd,
                     Buf *out, char *out_screenshot_path, size_t ss_cap) {
    if (out_screenshot_path && ss_cap > 0) out_screenshot_path[0] = '\0';
    if (!out) return -1;
    buf_clear(out);
    if (!mgr) return screen_json_err(out, "screen manager not initialized");

    Arena a; arena_init(&a, 4096);
    char jerr[128] = "";
    const char *js = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(&a, js, strlen(js), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) {
        screen_json_err(out, "invalid JSON: %s", jerr[0] ? jerr : "object expected");
        arena_free(&a);
        return -1;
    }

    const char *action = json_str(args, "action", NULL);
    if (!action || !action[0]) {
        screen_json_err(out, "missing required field: action");
        arena_free(&a);
        return -1;
    }

    int rc = -1;
    if (strcmp(action, "create") == 0) rc = action_create(mgr, args, cwd, out);
    else if (strcmp(action, "list") == 0) rc = action_list(mgr, out);
    else if (strcmp(action, "close") == 0) rc = action_close(mgr, args, out);
    else {
        pthread_mutex_lock(&mgr->mu);
        ScreenSession *s = mgr_resolve_target_locked(mgr, args, out);
        if (!s) { pthread_mutex_unlock(&mgr->mu); arena_free(&a); return -1; }
        s->in_flight++;
        s->last_used_ms = now_ms();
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
