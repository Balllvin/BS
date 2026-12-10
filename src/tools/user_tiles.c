#include "screen_int.h"

#ifdef __linux__

static int tiles_linux(const char *action, const Json *args,
                       int64_t workspace, const char *layout, Buf *out) {
    char hypr_bin[PATH_MAX];
    if (!find_in_path("hyprctl", hypr_bin, sizeof(hypr_bin))) {
        return screen_json_err(out, "hyprctl not found in PATH");
    }

    if (!strcmp(action, "list")) {
        Buf ws_out, cl_out;
        buf_init(&ws_out); buf_init(&cl_out);
        char *ws_argv[] = { hypr_bin, "workspaces", "-j", NULL };
        char *cl_argv[] = { hypr_bin, "clients", "-j", NULL };
        int c1 = -1, c2 = -1;
        if (screen_run_argv(ws_argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &ws_out, &c1) != 0 || c1 != 0 ||
            screen_run_argv(cl_argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cl_out, &c2) != 0 || c2 != 0) {
            screen_json_err(out, "hyprctl query failed: %s %s",
                            ws_out.data ? ws_out.data : "", cl_out.data ? cl_out.data : "");
            buf_free(&ws_out); buf_free(&cl_out);
            return -1;
        }
        Arena a; arena_init(&a, 8192);
        char e1[64] = "", e2[64] = "";
        Json *ws_json = json_parse(&a, ws_out.data ? ws_out.data : "[]", ws_out.len, e1, sizeof(e1));
        Json *cl_json = json_parse(&a, cl_out.data ? cl_out.data : "[]", cl_out.len, e2, sizeof(e2));
        buf_free(&ws_out); buf_free(&cl_out);

        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "backend", json_new_str(&a, "hyprland"));
        json_obj_set(&a, res, "workspaces", ws_json ? ws_json : json_new_arr(&a));
        json_obj_set(&a, res, "clients", cl_json ? cl_json : json_new_arr(&a));
        json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "focus_workspace")) {
        char disp[64];
        snprintf(disp, sizeof(disp), "o.workspaces.focus(%lld)", (long long)workspace);
        char *argv[] = { hypr_bin, "dispatch", disp, NULL };
        Buf cmd_out; buf_init(&cmd_out);
        int code = -1;
        int rc = screen_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
        if (rc != 0 || code != 0) {
            screen_json_err(out, "hyprctl focus_workspace failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_printf(out, "{\"ok\":true,\"backend\":\"hyprland\",\"action\":\"focus_workspace\",\"workspace\":%lld}",
                   (long long)workspace);
        return 0;
    }

    if (!strcmp(action, "move_window")) {
        const char *addr = screen_json_str_any(args, "address", "window", NULL);
        char disp[128];
        Buf cmd_out; buf_init(&cmd_out);
        int code = -1, rc = -1;
        if (addr && addr[0]) {
            if (!screen_valid_ident(addr, 64)) {
                buf_free(&cmd_out); return screen_json_err(out, "invalid window address");
            }
            snprintf(disp, sizeof(disp), "%lld,address:%s", (long long)workspace, addr);
            char *argv[] = { hypr_bin, "dispatch", "movetoworkspace", disp, NULL };
            rc = screen_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
        } else {
            snprintf(disp, sizeof(disp), "o.workspaces.move_to(%lld)", (long long)workspace);
            char *argv[] = { hypr_bin, "dispatch", disp, NULL };
            rc = screen_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
            if (rc != 0 || code != 0) {
                snprintf(disp, sizeof(disp), "%lld", (long long)workspace);
                char *fb[] = { hypr_bin, "dispatch", "movetoworkspace", disp, NULL };
                rc = screen_run_argv(fb, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
            }
        }
        if (rc != 0 || code != 0) {
            screen_json_err(out, "hyprctl move_window failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_printf(out, "{\"ok\":true,\"backend\":\"hyprland\",\"action\":\"move_window\",\"workspace\":%lld}",
                   (long long)workspace);
        return 0;
    }

    char *argv[] = { hypr_bin, "keyword", "general:layout", (char *)layout, NULL };
    Buf cmd_out; buf_init(&cmd_out);
    int code = -1;
    int rc = screen_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
    if (rc != 0 || code != 0) {
        screen_json_err(out, "hyprctl set_layout failed: %s", cmd_out.data ? cmd_out.data : "");
        buf_free(&cmd_out); return -1;
    }
    buf_free(&cmd_out);
    buf_printf(out, "{\"ok\":true,\"backend\":\"hyprland\",\"action\":\"set_layout\",\"layout\":\"%s\"}", layout);
    return 0;
}

#endif /* __linux__ */

#ifdef __APPLE__

static int tiles_macos(const char *action, const Json *args,
                       int64_t workspace, const char *layout, Buf *out) {
    (void)layout;
    Arena a; arena_init(&a, 8192);

    if (!strcmp(action, "list")) {
        Json *q = json_new_obj(&a);
        Buf raw; buf_init(&raw);
        if (screen_macos_cua_call("list_windows", q, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out) != 0) {
            buf_free(&raw); arena_free(&a); return -1;
        }
        char jerr[64] = "";
        Json *parsed = json_parse(&a, raw.data ? raw.data : "", raw.len, jerr, sizeof(jerr));
        buf_free(&raw);
        Json *wins = parsed ? json_get(parsed, "windows") : NULL;
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "backend", json_new_str(&a, "macos"));
        json_obj_set(&a, res, "windows", wins ? wins : json_new_arr(&a));
        json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "focus_workspace")) {
        pid_t pid = (pid_t)json_i64(args, "pid", 0);
        if (pid > 0) {
            Json *p = json_new_obj(&a);
            json_obj_set(&a, p, "pid", json_new_num(&a, (double)pid));
            Buf raw; buf_init(&raw);
            int rc = screen_macos_cua_call("bring_to_front", p, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out);
            buf_free(&raw);
            if (rc != 0) { arena_free(&a); return -1; }
            buf_printf(out, "{\"ok\":true,\"backend\":\"macos\",\"action\":\"focus_workspace\",\"workspace\":%lld,\"pid\":%d}",
                       (long long)workspace, (int)pid);
            arena_free(&a);
            return 0;
        }
        const char *app = screen_json_str_any(args, "app", "name", NULL);
        char script[160];
        if (app && app[0]) {
            if (!screen_valid_ident(app, 64)) { arena_free(&a); return screen_json_err(out, "invalid app name"); }
            snprintf(script, sizeof(script), "tell application \"%s\" to activate", app);
        } else {
            static const int space_keycodes[5] = { 18, 19, 20, 21, 23 };
            snprintf(script, sizeof(script),
                     "tell application \"System Events\" to key code %d using control down",
                     space_keycodes[workspace - 1]);
        }
        char *argv[] = { "osascript", "-e", script, NULL };
        Buf cmd_out; buf_init(&cmd_out);
        int code = -1;
        int rc = screen_run_argv(argv, NULL, NULL, SCREEN_CMD_TIMEOUT_MS, &cmd_out, &code);
        if (rc != 0 || code != 0) {
            screen_json_err(out, "osascript focus failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); arena_free(&a); return -1;
        }
        buf_free(&cmd_out);
        buf_printf(out, "{\"ok\":true,\"backend\":\"macos\",\"action\":\"focus_workspace\",\"workspace\":%lld}",
                   (long long)workspace);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "move_window")) {
        pid_t pid = (pid_t)json_i64(args, "pid", 0);
        if (pid > 0) {
            Json *p = json_new_obj(&a);
            json_obj_set(&a, p, "pid", json_new_num(&a, (double)pid));
            Buf raw; buf_init(&raw);
            int rc = screen_macos_cua_call("bring_to_front", p, NULL, SCREEN_CMD_TIMEOUT_MS, &raw, out);
            buf_free(&raw);
            if (rc != 0) { arena_free(&a); return -1; }
            buf_printf(out, "{\"ok\":true,\"backend\":\"macos\",\"action\":\"move_window\",\"workspace\":%lld,\"pid\":%d}",
                       (long long)workspace, (int)pid);
            arena_free(&a);
            return 0;
        }
        arena_free(&a);
        return screen_json_err(out, "move_window on macOS requires explicit pid");
    }

    arena_free(&a);
    return screen_json_err(out, "set_layout is only supported on Hyprland/Linux");
}

#endif /* __APPLE__ */

int user_tiles_tool_exec(const char *args_json, Buf *out) {
    if (!out) return -1;
    buf_clear(out);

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
    if (strcmp(action, "list") != 0 && strcmp(action, "focus_workspace") != 0 &&
        strcmp(action, "move_window") != 0 && strcmp(action, "set_layout") != 0) {
        screen_json_err(out, "unknown user_tiles action '%s'", action);
        arena_free(&a);
        return -1;
    }

    int64_t workspace = 0;
    if (!strcmp(action, "focus_workspace") || !strcmp(action, "move_window")) {
        Json *wsj = json_get(args, "workspace");
        if (!wsj || wsj->kind != J_NUM) {
            screen_json_err(out, "%s requires integer workspace in 1..5", action);
            arena_free(&a);
            return -1;
        }
        workspace = (int64_t)wsj->u.num;
        if ((double)workspace != wsj->u.num || workspace < 1 || workspace > 5) {
            screen_json_err(out, "workspace must be an integer in 1..5 (got %g)", wsj->u.num);
            arena_free(&a);
            return -1;
        }
    }

    const char *layout = NULL;
    if (!strcmp(action, "set_layout")) {
        layout = json_str(args, "layout", NULL);
        if (!screen_valid_ident(layout, 32)) {
            screen_json_err(out, "set_layout requires valid layout identifier");
            arena_free(&a);
            return -1;
        }
    }

    int rc = -1;
#ifdef __linux__
    rc = tiles_linux(action, args, workspace, layout, out);
#elif defined(__APPLE__)
    rc = tiles_macos(action, args, workspace, layout, out);
#else
    rc = screen_json_err(out, "user_tiles unsupported on this platform");
#endif
    arena_free(&a);
    return rc;
}
