#include "bs_agent.h"

#ifdef __APPLE__

bool screen_macos_find_cua(char *out, size_t cap) {
    const char *env_p = getenv("BSCODE_CUA_DRIVER");
    struct stat st;
    if (env_p && env_p[0] && stat(env_p, &st) == 0 && !S_ISDIR(st.st_mode) && access(env_p, X_OK) == 0) {
        snprintf(out, cap, "%s", env_p);
        return true;
    }
    if (find_in_path("cua-driver", out, cap)) return true;
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char cand[PATH_MAX];
        snprintf(cand, sizeof(cand), "%s/.local/bin/cua-driver", home);
        if (stat(cand, &st) == 0 && !S_ISDIR(st.st_mode) && access(cand, X_OK) == 0) {
            snprintf(out, cap, "%s", cand);
            return true;
        }
    }
    return false;
}

static void macos_record_owned_pid(ScreenMgr *mgr, ScreenSession *s, pid_t pid) {
    if (pid <= 1) return;
    pthread_mutex_lock(&mgr->mu);
    for (size_t i = 0; i < s->n_owned_pids; i++) {
        if (s->owned_pids[i] == pid) { pthread_mutex_unlock(&mgr->mu); return; }
    }
    if (s->n_owned_pids == s->cap_owned_pids) {
        size_t ncap = s->cap_owned_pids ? s->cap_owned_pids * 2 : 8;
        pid_t *arr = (pid_t *)realloc(s->owned_pids, ncap * sizeof(pid_t));
        if (arr) { s->owned_pids = arr; s->cap_owned_pids = ncap; }
    }
    if (s->n_owned_pids < s->cap_owned_pids) s->owned_pids[s->n_owned_pids++] = pid;
    pthread_mutex_unlock(&mgr->mu);
}

int screen_macos_cua_call(const char *tool, const Json *payload, const char *ss_out_file,
                          int timeout_ms, Buf *raw_out, Buf *err_out) {
    char cua_bin[PATH_MAX];
    if (!screen_macos_find_cua(cua_bin, sizeof(cua_bin))) {
        return screen_json_err(err_out, "cua-driver not found in PATH or ~/.local/bin/cua-driver");
    }

    Buf json_arg; buf_init(&json_arg);
    if (payload) json_write(&json_arg, payload);
    else buf_puts(&json_arg, "{}");

    char *argv[8];
    size_t argc = 0;
    argv[argc++] = cua_bin;
    argv[argc++] = "call";
    argv[argc++] = (char *)tool;
    argv[argc++] = json_arg.data;
    if (ss_out_file && ss_out_file[0]) {
        argv[argc++] = "--screenshot-out-file";
        argv[argc++] = (char *)ss_out_file;
    }
    argv[argc] = NULL;

    int code = -1;
    int rc = bs_run_argv(argv, NULL, NULL, timeout_ms, 4U * 1024U * 1024U, raw_out, &code);
    buf_free(&json_arg);
    if (rc != 0 || code != 0) {
        return screen_json_err(err_out, "cua-driver %s failed (exit %d): %s",
                               tool, code, (raw_out && raw_out->data) ? raw_out->data : "");
    }
    return 0;
}

static const char *macos_map_mod(const char *m) {
    if (!strcasecmp(m, "super") || !strcasecmp(m, "command") || !strcasecmp(m, "meta") ||
        !strcasecmp(m, "win") || !strcasecmp(m, "logo")) return "cmd";
    if (!strcasecmp(m, "control")) return "ctrl";
    if (!strcasecmp(m, "alt") || !strcasecmp(m, "opt")) return "option";
    return m;
}

static const char *macos_map_key(const char *k) {
    if (!strcasecmp(k, "enter")) return "return";
    if (!strcasecmp(k, "esc")) return "escape";
    if (!strcasecmp(k, "backspace")) return "delete";
    return k;
}

static uint64_t macos_pick_best_window_id(const Json *wins) {
    if (!wins || wins->kind != J_ARR || wins->u.arr.len == 0) return 0;
    uint64_t best_titled = 0, best_any = 0;
    double best_titled_area = -1.0, best_any_area = -1.0;
    for (size_t i = 0; i < wins->u.arr.len; i++) {
        const Json *w = wins->u.arr.items[i];
        if (!w || w->kind != J_OBJ) continue;
        uint64_t wid = (uint64_t)json_i64(w, "window_id", 0);
        if (!wid) continue;
        const char *tl = json_str(w, "title", "");
        const Json *b = json_get(w, "bounds");
        double ww = b ? json_num(b, "width", 0.0) : json_num(w, "width", 0.0);
        double hh = b ? json_num(b, "height", 0.0) : json_num(w, "height", 0.0);
        double area = (ww > 0 && hh > 0) ? (ww * hh) : 0.0;
        if (tl && tl[0] && area > best_titled_area) { best_titled_area = area; best_titled = wid; }
        if (area > best_any_area) { best_any_area = area; best_any = wid; }
    }
    return best_titled ? best_titled : best_any;
}

static void macos_read_png_dims(const char *path, int *w_out, int *h_out) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return;
    unsigned char hdr[24];
    size_t nr = fread(hdr, 1, sizeof(hdr), fp);
    fclose(fp);
    if (nr == 24 && memcmp(hdr, "\x89PNG\r\n\x1a\n", 8) == 0) {
        int pw = (int)(((uint32_t)hdr[16] << 24) | ((uint32_t)hdr[17] << 16) | ((uint32_t)hdr[18] << 8) | hdr[19]);
        int ph = (int)(((uint32_t)hdr[20] << 24) | ((uint32_t)hdr[21] << 16) | ((uint32_t)hdr[22] << 8) | hdr[23]);
        if (pw > 0 && ph > 0) { *w_out = pw; *h_out = ph; }
    }
}

static uint64_t macos_lookup_first_window_id(pid_t pid, size_t *out_count) {
    if (out_count) *out_count = 0;
    Arena a; arena_init(&a, 4096);
    Json *q = json_new_obj(&a);
    if (pid > 0) json_obj_set(&a, q, "pid", json_new_num(&a, (double)pid));
    Buf raw, err; buf_init(&raw); buf_init(&err);
    uint64_t wid = 0;
    if (screen_macos_cua_call("list_windows", q, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, &err) == 0) {
        char jerr[64] = "";
        Json *parsed = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
        Json *wins = parsed ? json_get(parsed, "windows") : NULL;
        if (wins && wins->kind == J_ARR) {
            if (out_count) *out_count = wins->u.arr.len;
            wid = macos_pick_best_window_id(wins);
        }
    }
    buf_free(&raw); buf_free(&err);
    arena_free(&a);
    return wid;
}

static void macos_add_target_pos(Arena *a, Json *p, const Json *args) {
    int64_t eidx = json_i64(args, "element_index", -1);
    const char *etok = json_str(args, "element_token", NULL);
    if (etok && etok[0]) json_obj_set(a, p, "element_token", json_new_str(a, etok));
    if (eidx >= 0) json_obj_set(a, p, "element_index", json_new_num(a, (double)eidx));
    double x = 0, y = 0;
    if (screen_json_has_num(args, "x", &x) && screen_json_has_num(args, "y", &y)) {
        json_obj_set(a, p, "x", json_new_num(a, x));
        json_obj_set(a, p, "y", json_new_num(a, y));
    }
}

int screen_macos_create(ScreenSession *s, const Json *args, const char *cwd, Buf *out) {
    (void)args; (void)cwd; (void)out;
    char cua_bin[PATH_MAX];
    s->cua_available = screen_macos_find_cua(cua_bin, sizeof(cua_bin));
    return 0;
}

void screen_macos_teardown(ScreenSession *s) {
    for (size_t i = 0; i < s->n_owned_pids; i++) {
        if (s->owned_pids[i] > 1) bs_kill_pid(s->owned_pids[i], false);
    }
    free(s->owned_pids);
    s->owned_pids = NULL;
    s->n_owned_pids = 0;
}

int screen_macos_action(ScreenMgr *mgr, ScreenSession *s, const char *action,
                        const Json *args, Buf *out,
                        char *out_ss_path, size_t ss_cap) {
    char sid[64], state_dir[PATH_MAX];
    pid_t tpid = 0;
    uint64_t twid = 0, shot_n = 0;
    int width = 0, height = 0;

    pthread_mutex_lock(&mgr->mu);
    snprintf(sid, sizeof(sid), "%s", s->id);
    snprintf(state_dir, sizeof(state_dir), "%s", s->state_dir);
    tpid = s->target_pid;
    twid = s->target_window_id;
    width = s->width;
    height = s->height;
    if (!strcmp(action, "screenshot")) shot_n = ++s->shot_seq;
    pthread_mutex_unlock(&mgr->mu);

    pid_t arg_pid = (pid_t)json_i64(args, "pid", 0);
    if (arg_pid > 0) tpid = arg_pid;
    uint64_t arg_wid = (uint64_t)json_i64(args, "window_id", 0);
    if (arg_wid > 0) twid = arg_wid;

    if (!strcmp(action, "launch")) {
        const char *bundle_id = json_str(args, "bundle_id", NULL);
        const char *app = screen_json_str_any(args, "app", "name", NULL);
        if (!app) app = screen_json_str_any(args, "command", "cmd", NULL);
        if ((!bundle_id || !bundle_id[0]) && (!app || !app[0])) {
            return screen_json_err(out, "launch requires app, name, bundle_id, or command");
        }
        Arena a; arena_init(&a, 4096);
        Json *p = json_new_obj(&a);
        if (bundle_id && bundle_id[0]) json_obj_set(&a, p, "bundle_id", json_new_str(&a, bundle_id));
        else if (strchr(app, '.') && !strchr(app, ' ') && !strchr(app, '/')) {
            json_obj_set(&a, p, "bundle_id", json_new_str(&a, app));
        } else json_obj_set(&a, p, "name", json_new_str(&a, app));

        if (json_bool(args, "new_instance", false) || json_bool(args, "creates_new_application_instance", false)) {
            json_obj_set(&a, p, "creates_new_application_instance", json_new_bool(&a, true));
        }
        Json *urls = json_get(args, "urls");
        if (urls && urls->kind == J_ARR) json_obj_set(&a, p, "urls", urls);

        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("launch_app", p, NULL, SCREEN_LAUNCH_TIMEOUT_MS, &raw, out) != 0) {
            buf_free(&raw); arena_free(&a); return -1;
        }
        char jerr[64] = "";
        Json *resp = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
        buf_free(&raw);

        pid_t lpid = resp ? (pid_t)json_i64(resp, "pid", 0) : 0;
        uint64_t lwid = 0;
        size_t wcnt = 0;
        Json *wins = resp ? json_get(resp, "windows") : NULL;
        if (wins && wins->kind == J_ARR) {
            wcnt = wins->u.arr.len;
            lwid = macos_pick_best_window_id(wins);
        }
        const char *lname = resp ? json_str(resp, "name", app ? app : "") : (app ? app : "");
        if (lpid > 0 && lwid == 0) lwid = macos_lookup_first_window_id(lpid, &wcnt);
        if (lpid > 0) {
            macos_record_owned_pid(mgr, s, lpid);
            pthread_mutex_lock(&mgr->mu);
            s->target_pid = lpid;
            if (lwid > 0) s->target_window_id = lwid;
            snprintf(s->target_app, sizeof(s->target_app), "%s", lname);
            pthread_mutex_unlock(&mgr->mu);
        }

        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "pid", json_new_num(&a, (double)lpid));
        json_obj_set(&a, res, "window_id", json_new_num(&a, (double)lwid));
        json_obj_set(&a, res, "app", json_new_str(&a, lname));
        json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)wcnt));
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "screenshot")) {
        char spath[PATH_MAX];
        snprintf(spath, sizeof(spath), "%s/shot-%llu.png", state_dir, (unsigned long long)shot_n);
        size_t wcnt = 0;
        if (tpid > 0 && twid == 0) {
            twid = macos_lookup_first_window_id(tpid, &wcnt);
            if (twid > 0) {
                pthread_mutex_lock(&mgr->mu); s->target_window_id = twid; pthread_mutex_unlock(&mgr->mu);
            }
        }
        Arena a; arena_init(&a, 8192);
        if (tpid > 0 && twid > 0) {
            Json *p = json_new_obj(&a);
            json_obj_set(&a, p, "pid", json_new_num(&a, (double)tpid));
            json_obj_set(&a, p, "window_id", json_new_num(&a, (double)twid));
            json_obj_set(&a, p, "screenshot_out_file", json_new_str(&a, spath));
            Buf raw; buf_init(&raw);
            if (screen_macos_cua_call("get_window_state", p, spath, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
                buf_free(&raw); arena_free(&a); return -1;
            }
            struct stat st;
            if (stat(spath, &st) == 0 && out_ss_path && ss_cap > 0) snprintf(out_ss_path, ss_cap, "%s", spath);
            char jerr[64] = "";
            Json *resp = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
            buf_free(&raw);
            Json *elems = resp ? json_get(resp, "elements") : NULL;
            size_t ecnt = (elems && elems->kind == J_ARR) ? elems->u.arr.len : 0;
            int cap_w = width, cap_h = height;
            macos_read_png_dims(spath, &cap_w, &cap_h);
            const char *wttl = resp ? json_str(json_get(resp, "window"), "title", json_str(resp, "title", "")) : "";

            Json *res = json_new_obj(&a);
            json_obj_set(&a, res, "ok", json_new_bool(&a, true));
            json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
            json_obj_set(&a, res, "pid", json_new_num(&a, (double)tpid));
            json_obj_set(&a, res, "window_id", json_new_num(&a, (double)twid));
            if (wttl && wttl[0]) json_obj_set(&a, res, "title", json_new_str(&a, wttl));
            json_obj_set(&a, res, "path", json_new_str(&a, spath));
            json_obj_set(&a, res, "width", json_new_num(&a, (double)cap_w));
            json_obj_set(&a, res, "height", json_new_num(&a, (double)cap_h));
            json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)(wcnt > 0 ? wcnt : 1)));
            json_obj_set(&a, res, "elements_count", json_new_num(&a, (double)ecnt));
            buf_clear(out); json_write(out, res);
            arena_free(&a);
            return 0;
        }

        Json *q = json_new_obj(&a);
        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("list_windows", q, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
            buf_free(&raw); arena_free(&a); return -1;
        }
        char jerr[64] = "";
        Json *resp = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
        buf_free(&raw);
        Json *wins = resp ? json_get(resp, "windows") : NULL;
        wcnt = (wins && wins->kind == J_ARR) ? wins->u.arr.len : 0;
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "path", json_new_str(&a, ""));
        json_obj_set(&a, res, "width", json_new_num(&a, (double)width));
        json_obj_set(&a, res, "height", json_new_num(&a, (double)height));
        json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)wcnt));
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "windows")) {
        Arena a; arena_init(&a, 8192);
        Json *q = json_new_obj(&a);
        if (tpid > 0 && json_bool(args, "only_screen_pid", false)) {
            json_obj_set(&a, q, "pid", json_new_num(&a, (double)tpid));
        }
        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("list_windows", q, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
            buf_free(&raw); arena_free(&a); return -1;
        }
        char jerr[64] = "";
        Json *resp = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
        buf_free(&raw);
        Json *wins = resp ? json_get(resp, "windows") : NULL;
        size_t wcnt = (wins && wins->kind == J_ARR) ? wins->u.arr.len : 0;
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)wcnt));
        json_obj_set(&a, res, "windows", wins ? wins : json_new_arr(&a));
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "focus")) {
        if (arg_pid <= 0 && arg_wid == 0) return screen_json_err(out, "focus requires pid or window_id");
        pthread_mutex_lock(&mgr->mu);
        if (arg_pid > 0) s->target_pid = arg_pid;
        if (arg_wid > 0) s->target_window_id = arg_wid;
        tpid = s->target_pid;
        twid = s->target_window_id;
        pthread_mutex_unlock(&mgr->mu);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"pid\":%d,\"window_id\":%llu}",
                   sid, (int)tpid, (unsigned long long)twid);
        return 0;
    }

    if (!strcmp(action, "move")) {
        double x = 0, y = 0;
        if (!screen_json_has_num(args, "x", &x) || !screen_json_has_num(args, "y", &y)) {
            return screen_json_err(out, "move requires numeric x and y");
        }
        Arena a; arena_init(&a, 1024);
        Json *p = json_new_obj(&a);
        json_obj_set(&a, p, "x", json_new_num(&a, x));
        json_obj_set(&a, p, "y", json_new_num(&a, y));
        json_obj_set(&a, p, "session", json_new_str(&a, sid));
        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("move_cursor", p, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
            buf_free(&raw); arena_free(&a); return -1;
        }
        buf_free(&raw); arena_free(&a);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"move\",\"x\":%g,\"y\":%g}", sid, x, y);
        return 0;
    }

    if (tpid <= 0) {
        return screen_json_err(out, "%s requires a target pid (launch an app first or pass pid)", action);
    }

    Arena a; arena_init(&a, 2048);
    Json *p = json_new_obj(&a);
    json_obj_set(&a, p, "pid", json_new_num(&a, (double)tpid));
    if (twid > 0) json_obj_set(&a, p, "window_id", json_new_num(&a, (double)twid));

    const char *cua_tool = NULL;
    if (!strcmp(action, "click") || !strcmp(action, "double_click") || !strcmp(action, "right_click")) {
        double x = 0, y = 0;
        bool has_xy = screen_json_has_num(args, "x", &x) && screen_json_has_num(args, "y", &y);
        bool has_el = json_i64(args, "element_index", -1) >= 0 || json_str(args, "element_token", NULL) != NULL;
        if (!has_xy && !has_el) {
            arena_free(&a);
            return screen_json_err(out, "%s requires (x, y) or element_index/element_token", action);
        }
        macos_add_target_pos(&a, p, args);
        if (!strcmp(action, "click")) {
            const char *btn = json_str(args, "button", NULL);
            if (btn && btn[0]) json_obj_set(&a, p, "button", json_new_str(&a, btn));
        }
        cua_tool = action;
    } else if (!strcmp(action, "drag")) {
        double fx = 0, fy = 0, tx = 0, ty = 0;
        if (!screen_json_has_num(args, "from_x", &fx) || !screen_json_has_num(args, "from_y", &fy) ||
            !screen_json_has_num(args, "to_x", &tx) || !screen_json_has_num(args, "to_y", &ty)) {
            arena_free(&a);
            return screen_json_err(out, "drag requires from_x, from_y, to_x, to_y");
        }
        json_obj_set(&a, p, "from_x", json_new_num(&a, fx));
        json_obj_set(&a, p, "from_y", json_new_num(&a, fy));
        json_obj_set(&a, p, "to_x", json_new_num(&a, tx));
        json_obj_set(&a, p, "to_y", json_new_num(&a, ty));
        int64_t steps = json_i64(args, "steps", 0);
        if (steps > 0) json_obj_set(&a, p, "steps", json_new_num(&a, (double)steps));
        cua_tool = "drag";
    } else if (!strcmp(action, "scroll")) {
        const char *dir = json_str(args, "direction", NULL);
        if (!dir || !dir[0]) {
            int64_t dy = json_i64(args, "dy", 0), dx = json_i64(args, "dx", 0);
            dir = (dy < 0) ? "up" : (dy > 0) ? "down" : (dx < 0) ? "left" : (dx > 0) ? "right" : "down";
        }
        json_obj_set(&a, p, "direction", json_new_str(&a, dir));
        int64_t amount = json_i64(args, "amount", 3);
        if (amount < 1) amount = 1;
        if (amount > 50) amount = 50;
        json_obj_set(&a, p, "amount", json_new_num(&a, (double)amount));
        const char *by = json_str(args, "by", NULL);
        if (by && by[0]) json_obj_set(&a, p, "by", json_new_str(&a, by));
        macos_add_target_pos(&a, p, args);
        cua_tool = "scroll";
    } else if (!strcmp(action, "type")) {
        const char *text = json_str(args, "text", NULL);
        if (!text) { arena_free(&a); return screen_json_err(out, "type requires text"); }
        json_obj_set(&a, p, "text", json_new_str(&a, text));
        macos_add_target_pos(&a, p, args);
        cua_tool = "type_text";
    } else if (!strcmp(action, "key")) {
        const char *key = json_str(args, "key", NULL);
        if (!key || !key[0]) { arena_free(&a); return screen_json_err(out, "key requires key"); }
        json_obj_set(&a, p, "key", json_new_str(&a, macos_map_key(key)));
        Json *mods = json_get(args, "modifiers");
        if (mods && mods->kind == J_ARR) json_obj_set(&a, p, "modifiers", mods);
        macos_add_target_pos(&a, p, args);
        cua_tool = "press_key";
    } else if (!strcmp(action, "hotkey")) {
        char toks[8][32];
        size_t nt = screen_split_hotkey(args, toks, 8);
        if (nt == 0) { arena_free(&a); return screen_json_err(out, "hotkey requires hotkey string or keys array"); }
        if (nt == 1) {
            json_obj_set(&a, p, "key", json_new_str(&a, macos_map_key(toks[0])));
            cua_tool = "press_key";
        } else {
            Json *karr = json_new_arr(&a);
            for (size_t i = 0; i + 1 < nt; i++) json_arr_push(&a, karr, json_new_str(&a, macos_map_mod(toks[i])));
            json_arr_push(&a, karr, json_new_str(&a, macos_map_key(toks[nt - 1])));
            json_obj_set(&a, p, "keys", karr);
            cua_tool = "hotkey";
        }
    } else {
        arena_free(&a);
        return screen_json_err(out, "unknown screen action '%s'", action);
    }

    Buf raw; buf_init(&raw);
    if (screen_macos_cua_call(cua_tool, p, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
        buf_free(&raw); arena_free(&a); return -1;
    }

    Json *res = json_new_obj(&a);
    json_obj_set(&a, res, "ok", json_new_bool(&a, true));
    json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
    json_obj_set(&a, res, "action", json_new_str(&a, action));
    json_obj_set(&a, res, "pid", json_new_num(&a, (double)tpid));
    char jerr[64] = "";
    Json *drv = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
    if (drv && drv->kind == J_OBJ) json_obj_set(&a, res, "driver", drv);
    buf_free(&raw);
    buf_clear(out); json_write(out, res);
    arena_free(&a);
    return 0;
}

#endif /* __APPLE__ */
