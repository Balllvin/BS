#include "bs_agent.h"

#ifdef __linux__

static void linux_record_child(ScreenMgr *mgr, ScreenSession *s, pid_t pid) {
    if (pid <= 1) return;
    pthread_mutex_lock(&mgr->mu);
    if (s->n_child_pids == s->cap_child_pids) {
        size_t ncap = s->cap_child_pids ? s->cap_child_pids * 2 : 8;
        pid_t *arr = (pid_t *)realloc(s->child_pids, ncap * sizeof(pid_t));
        if (arr) { s->child_pids = arr; s->cap_child_pids = ncap; }
    }
    if (s->n_child_pids < s->cap_child_pids) s->child_pids[s->n_child_pids++] = pid;
    pthread_mutex_unlock(&mgr->mu);
}

static char **linux_sanitized_env_ov(const BsEnvOverride *ov, size_t n_ov) {
    char **envp = bs_build_env_ov(ov, n_ov); if (!envp) return NULL;
    size_t w = 0;
    for (size_t r = 0; envp[r]; r++) {
        const char *eq = strchr(envp[r], '='); size_t kl = eq ? (size_t)(eq - envp[r]) : strlen(envp[r]);
        char kn[256]; snprintf(kn, sizeof(kn), "%.*s", (int)(kl < 255 ? kl : 255), envp[r]);
        if (is_sensitive_env_name(kn)) free(envp[r]); else envp[w++] = envp[r];
    }
    envp[w] = NULL; return envp;
}
static int linux_run_sway_env(const char *key, const char *val, bool clr_disp,
                              char *const argv[], Buf *out_buf, int *out_exit) {
    const BsEnvOverride ov[3] = { { key, val }, { "HYPRLAND_INSTANCE_SIGNATURE", NULL }, { "DISPLAY", NULL } };
    char **envp = linux_sanitized_env_ov(ov, clr_disp ? 3 : 2);
    if (!envp) return -1;
    int rc = bs_run_argv(argv, envp, NULL, SCREEN_CMD_TIMEOUT_MS, 4U * 1024U * 1024U, out_buf, out_exit);
    bs_free_env(envp);
    return rc;
}

static int linux_run_swaymsg(const char *swaysock, char *const argv[], Buf *out_buf, int *out_exit) {
    return linux_run_sway_env("SWAYSOCK", swaysock, false, argv, out_buf, out_exit);
}

static int linux_run_wtype(const char *wayland_display, char *const argv[], Buf *out_buf, int *out_exit) {
    return linux_run_sway_env("WAYLAND_DISPLAY", wayland_display, true, argv, out_buf, out_exit);
}

static const char *linux_map_key(const char *k, char *tmp, size_t cap) {
    if (!k) return "";
    static const struct { const char *in, *out; } map[] = {
        {"return", "Return"}, {"enter", "Return"}, {"esc", "Escape"}, {"escape", "Escape"},
        {"tab", "Tab"}, {"space", "space"}, {"backspace", "BackSpace"}, {"delete", "Delete"},
        {"del", "Delete"}, {"up", "Up"}, {"down", "Down"}, {"left", "Left"}, {"right", "Right"},
        {"home", "Home"}, {"end", "End"}, {"pageup", "Page_Up"}, {"page_up", "Page_Up"},
        {"pagedown", "Page_Down"}, {"page_down", "Page_Down"},
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        if (!strcasecmp(k, map[i].in)) return map[i].out;
    }
    if ((k[0] == 'f' || k[0] == 'F') && isdigit((unsigned char)k[1])) {
        snprintf(tmp, cap, "F%s", k + 1);
        return tmp;
    }
    return k;
}

static const char *linux_map_mod(const char *m) {
    if (!strcasecmp(m, "ctrl") || !strcasecmp(m, "control")) return "ctrl";
    if (!strcasecmp(m, "shift")) return "shift";
    if (!strcasecmp(m, "alt") || !strcasecmp(m, "option") || !strcasecmp(m, "opt")) return "alt";
    if (!strcasecmp(m, "super") || !strcasecmp(m, "cmd") || !strcasecmp(m, "command") ||
        !strcasecmp(m, "meta") || !strcasecmp(m, "win") || !strcasecmp(m, "logo")) return "logo";
    return m;
}

static void linux_collect_windows(Arena *a, const Json *node, Json *arr) {
    if (!node || node->kind != J_OBJ) return;
    const char *ntype = json_str(node, "type", "");
    Json *sub = json_get(node, "nodes");
    Json *flt = json_get(node, "floating_nodes");
    bool has_sub = (sub && sub->kind == J_ARR && sub->u.arr.len > 0);
    bool has_flt = (flt && flt->kind == J_ARR && flt->u.arr.len > 0);

    if ((!strcmp(ntype, "con") || !strcmp(ntype, "floating_con")) &&
        (json_str(node, "app_id", NULL) != NULL || json_i64(node, "pid", 0) > 0 ||
         (!has_sub && !has_flt && json_str(node, "name", NULL) != NULL))) {
        Json *rec = json_new_obj(a);
        json_obj_set(a, rec, "id", json_new_num(a, (double)json_i64(node, "id", 0)));
        const char *app_id = json_str(node, "app_id", "");
        if (!app_id[0]) {
            Json *wp = json_get(node, "window_properties");
            if (wp) app_id = json_str(wp, "class", "");
        }
        json_obj_set(a, rec, "app_id", json_new_str(a, app_id));
        json_obj_set(a, rec, "name", json_new_str(a, json_str(node, "name", "")));
        Json *rect = json_get(node, "rect");
        if (rect && rect->kind == J_OBJ) json_obj_set(a, rec, "rect", rect);
        json_obj_set(a, rec, "focused", json_new_bool(a, json_bool(node, "focused", false)));
        json_arr_push(a, arr, rec);
    }
    if (sub && sub->kind == J_ARR) {
        for (size_t i = 0; i < sub->u.arr.len; i++) linux_collect_windows(a, sub->u.arr.items[i], arr);
    }
    if (flt && flt->kind == J_ARR) {
        for (size_t i = 0; i < flt->u.arr.len; i++) linux_collect_windows(a, flt->u.arr.items[i], arr);
    }
}

static size_t linux_count_windows(const char *swaysock, Arena *a, Json **out_arr) {
    if (out_arr) *out_arr = json_new_arr(a);
    Buf raw; buf_init(&raw);
    char *argv[] = { "swaymsg", "-t", "get_tree", NULL };
    int code = -1;
    if (linux_run_swaymsg(swaysock, argv, &raw, &code) != 0 || code != 0) {
        buf_free(&raw); return 0;
    }
    char err[128] = "";
    Json *tree = json_parse(a, raw.data ? raw.data : "", raw.len, err, sizeof(err));
    buf_free(&raw);
    if (!tree) return 0;
    Json *arr = out_arr ? *out_arr : json_new_arr(a);
    linux_collect_windows(a, tree, arr);
    return arr->u.arr.len;
}

int screen_linux_create(ScreenSession *s, Buf *out) {
    char sway_bin[PATH_MAX];
    if (!find_in_path("sway", sway_bin, sizeof(sway_bin))) {
        return screen_json_err(out, "sway not found in PATH");
    }

    char conf_path[PATH_MAX], ready_path[PATH_MAX], log_path[PATH_MAX];
    if (!bs_path_join2(conf_path, sizeof(conf_path), s->state_dir, "sway.conf") ||
        !bs_path_join2(ready_path, sizeof(ready_path), s->state_dir, "ready") ||
        !bs_path_join2(log_path, sizeof(log_path), s->state_dir, "sway.log"))
        return screen_json_err(out, "state_dir path too long");

    Buf conf; buf_init(&conf);
    buf_printf(&conf,
               "output HEADLESS-1 resolution %dx%d\n"
               "default_border none\n"
               "exec sh -c 'printf \"%%s\\n%%s\\n\" \"$WAYLAND_DISPLAY\" \"$SWAYSOCK\" > \"%s.tmp\" && mv \"%s.tmp\" \"%s\"'\n",
               s->width, s->height, ready_path, ready_path, ready_path);
    int wrc = write_atomic(conf_path, conf.data, conf.len, 0600);
    buf_free(&conf);
    if (wrc != 0) return screen_json_err(out, "failed to write sway.conf");

    const BsEnvOverride ov[] = {
        { "WAYLAND_DISPLAY", NULL }, { "DISPLAY", NULL }, { "HYPRLAND_INSTANCE_SIGNATURE", NULL },
        { "WLR_BACKENDS", "headless" }, { "WLR_LIBINPUT_NO_DEVICES", "1" },
    };
    char **envp = linux_sanitized_env_ov(ov, 5);
    if (!envp) return screen_json_err(out, "oom building sway env");

    pid_t pid = fork();
    if (pid < 0) { bs_free_env(envp); return screen_json_err(out, "fork failed for sway"); }
    if (pid == 0) {
        (void)setpgid(0, 0);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { (void)dup2(devnull, STDIN_FILENO); close(devnull); }
        int lfd = open(log_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
        if (lfd >= 0) { (void)dup2(lfd, STDOUT_FILENO); (void)dup2(lfd, STDERR_FILENO); close(lfd); }
        char *argv[] = { sway_bin, "-c", conf_path, NULL };
        execve(sway_bin, argv, envp);
        _exit(127);
    }
    bs_free_env(envp);
    s->sway_pid = pid;

    Buf ready; buf_init(&ready);
    uint64_t deadline = now_ms() + 4000ULL;
    bool got = false;
    while (now_ms() < deadline) {
        if (read_file_buf(ready_path, 4096, &ready) == 0 && ready.len > 0) {
            char *nl = (char *)memchr(ready.data, '\n', ready.len);
            if (nl) {
                size_t l1 = (size_t)(nl - ready.data);
                if (l1 > 0 && l1 < sizeof(s->wayland_display)) {
                    memcpy(s->wayland_display, ready.data, l1);
                    s->wayland_display[l1] = '\0';
                }
                char *rest = nl + 1;
                size_t rem = ready.len - (l1 + 1);
                char *nl2 = (char *)memchr(rest, '\n', rem);
                size_t l2 = nl2 ? (size_t)(nl2 - rest) : rem;
                if (l2 > 0 && l2 < sizeof(s->swaysock)) {
                    memcpy(s->swaysock, rest, l2);
                    s->swaysock[l2] = '\0';
                }
                if (s->wayland_display[0] && s->swaysock[0]) { got = true; break; }
            }
        }
        int st = 0;
        if (waitpid(pid, &st, WNOHANG) == pid) { s->sway_pid = 0; break; }
        bs_sleep_ms(25);
    }
    buf_free(&ready);

    if (!got) {
        if (s->sway_pid > 1) { bs_kill_pid(s->sway_pid, true); s->sway_pid = 0; }
        return screen_json_err(out, "headless sway did not become ready within 4000ms");
    }
    return 0;
}

void screen_linux_teardown(ScreenSession *s) {
    for (size_t i = 0; i < s->n_child_pids; i++) {
        if (s->child_pids[i] > 1) bs_kill_pid(s->child_pids[i], true);
    }
    free(s->child_pids);
    s->child_pids = NULL;
    s->n_child_pids = 0;
    if (s->sway_pid > 1) {
        bs_kill_pid(s->sway_pid, true);
        s->sway_pid = 0;
    }
}

int screen_linux_action(ScreenMgr *mgr, ScreenSession *s, const char *action,
                        const Json *args, const char *cwd, Buf *out,
                        char *out_ss_path, size_t ss_cap) {
    char swaysock[PATH_MAX], wayland[128], state_dir[PATH_MAX], sid[64];
    int width = 0, height = 0;
    uint64_t shot_n = 0;

    pthread_mutex_lock(&mgr->mu);
    snprintf(swaysock, sizeof(swaysock), "%s", s->swaysock);
    snprintf(wayland, sizeof(wayland), "%s", s->wayland_display);
    snprintf(state_dir, sizeof(state_dir), "%s", s->state_dir);
    snprintf(sid, sizeof(sid), "%s", s->id);
    width = s->width;
    height = s->height;
    if (!strcmp(action, "screenshot")) shot_n = ++s->shot_seq;
    pthread_mutex_unlock(&mgr->mu);

    if (!strcmp(action, "launch")) {
        const char *cmd = screen_json_str_any(args, "command", "cmd", NULL);
        if (!cmd) cmd = screen_json_str_any(args, "app", "name", NULL);
        if (!cmd || !cmd[0]) return screen_json_err(out, "launch requires command or app");

        const BsEnvOverride ov[] = {
            { "WAYLAND_DISPLAY", wayland }, { "SWAYSOCK", swaysock },
            { "XDG_CURRENT_DESKTOP", "sway" }, { "HYPRLAND_INSTANCE_SIGNATURE", NULL }, { "DISPLAY", NULL },
        };
        char **envp = linux_sanitized_env_ov(ov, 5);
        if (!envp) return screen_json_err(out, "oom");
        char app_log[PATH_MAX];
        if (!bs_path_join2(app_log, sizeof(app_log), state_dir, "app.log")) { bs_free_env(envp); return screen_json_err(out, "state_dir path too long"); }

        pid_t pid = fork();
        if (pid < 0) { bs_free_env(envp); return screen_json_err(out, "fork failed"); }
        if (pid == 0) {
            (void)setpgid(0, 0);
            int devnull = open("/dev/null", O_RDONLY);
            if (devnull >= 0) { (void)dup2(devnull, STDIN_FILENO); close(devnull); }
            int lfd = open(app_log, O_WRONLY | O_CREAT | O_APPEND, 0600);
            if (lfd >= 0) { (void)dup2(lfd, STDOUT_FILENO); (void)dup2(lfd, STDERR_FILENO); close(lfd); }
            if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
            char *argv[] = { "/bin/sh", "-c", (char *)cmd, NULL };
            execve("/bin/sh", argv, envp);
            _exit(127);
        }
        bs_free_env(envp);
        linux_record_child(mgr, s, pid);
        bs_sleep_ms(120);
        int lst = 0; pid_t lwr = waitpid(pid, &lst, WNOHANG);
        if (lwr == pid && (!WIFEXITED(lst) || WEXITSTATUS(lst) != 0))
            return screen_json_err(out, "launched command exited early (status %d)", WIFEXITED(lst) ? WEXITSTATUS(lst) : 128 + WTERMSIG(lst));

        Arena a; arena_init(&a, 1024);
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "pid", json_new_num(&a, (double)pid));
        json_obj_set(&a, res, "command", json_new_str(&a, cmd));
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "screenshot")) {
        char grim_bin[PATH_MAX];
        if (!find_in_path("grim", grim_bin, sizeof(grim_bin))) return screen_json_err(out, "grim not found in PATH");
        char spath[PATH_MAX], sfn[64]; snprintf(sfn, sizeof(sfn), "shot-%llu.png", (unsigned long long)shot_n);
        if (!bs_path_join2(spath, sizeof(spath), state_dir, sfn)) return screen_json_err(out, "state_dir path too long");
        Buf cmd_out; buf_init(&cmd_out);
        char *argv[] = { grim_bin, spath, NULL };
        int code = -1;
        int rc = linux_run_wtype(wayland, argv, &cmd_out, &code);
        if (rc != 0 || code != 0) {
            screen_json_err(out, "grim failed (exit %d): %s", code, cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        if (out_ss_path && ss_cap > 0) snprintf(out_ss_path, ss_cap, "%s", spath);

        Arena a; arena_init(&a, 4096);
        size_t wcnt = linux_count_windows(swaysock, &a, NULL);
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "path", json_new_str(&a, spath));
        json_obj_set(&a, res, "width", json_new_num(&a, (double)width));
        json_obj_set(&a, res, "height", json_new_num(&a, (double)height));
        json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)wcnt));
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "move") || !strcmp(action, "click") ||
        !strcmp(action, "double_click") || !strcmp(action, "right_click")) {
        double x = 0, y = 0;
        if (!screen_json_has_num(args, "x", &x) || !screen_json_has_num(args, "y", &y)) {
            return screen_json_err(out, "%s requires numeric x and y", action);
        }
        const char *btn = !strcmp(action, "right_click") ? "button3" : "button1";
        if (!strcmp(action, "click")) {
            const char *b = json_str(args, "button", "left");
            if (!strcmp(b, "right")) btn = "button3";
            else if (!strcmp(b, "middle")) btn = "button2";
        }
        char cmd_str[256];
        if (!strcmp(action, "move")) {
            snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor set %d %d", (int)llround(x), (int)llround(y));
        } else {
            snprintf(cmd_str, sizeof(cmd_str),
                     "seat seat0 cursor set %d %d, seat seat0 cursor press %s, seat seat0 cursor release %s",
                     (int)llround(x), (int)llround(y), btn, btn);
        }
        Buf cmd_out; buf_init(&cmd_out);
        char *argv[] = { "swaymsg", cmd_str, NULL };
        int code = -1;
        int rc = linux_run_swaymsg(swaysock, argv, &cmd_out, &code);
        if (rc == 0 && code == 0 && !strcmp(action, "double_click")) {
            bs_sleep_ms(50);
            snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor press %s, seat seat0 cursor release %s", btn, btn);
            rc = linux_run_swaymsg(swaysock, argv, &cmd_out, &code);
        }
        if (rc != 0 || code != 0) {
            screen_json_err(out, "swaymsg %s failed: %s", action, cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"%s\",\"x\":%d,\"y\":%d}",
                   sid, action, (int)llround(x), (int)llround(y));
        return 0;
    }

    if (!strcmp(action, "drag")) {
        double fx = 0, fy = 0, tx = 0, ty = 0;
        if (!screen_json_has_num(args, "from_x", &fx) || !screen_json_has_num(args, "from_y", &fy) ||
            !screen_json_has_num(args, "to_x", &tx) || !screen_json_has_num(args, "to_y", &ty)) {
            return screen_json_err(out, "drag requires from_x, from_y, to_x, to_y");
        }
        int steps = (int)json_i64(args, "steps", 10);
        if (steps < 1) steps = 1;
        if (steps > 50) steps = 50;
        char cmd_str[256];
        Buf cmd_out; buf_init(&cmd_out);
        char *argv[] = { "swaymsg", cmd_str, NULL };
        int code = -1;
        snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor set %d %d, seat seat0 cursor press button1",
                 (int)llround(fx), (int)llround(fy));
        if (linux_run_swaymsg(swaysock, argv, &cmd_out, &code) != 0 || code != 0) {
            screen_json_err(out, "swaymsg drag start failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        for (int st = 1; st <= steps; st++) {
            double t = (double)st / (double)steps;
            snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor set %d %d",
                     (int)llround(fx + (tx - fx) * t), (int)llround(fy + (ty - fy) * t));
            (void)linux_run_swaymsg(swaysock, argv, &cmd_out, &code);
            bs_sleep_ms(12);
        }
        snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor release button1");
        if (linux_run_swaymsg(swaysock, argv, &cmd_out, &code) != 0 || code != 0) {
            screen_json_err(out, "swaymsg drag release failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"drag\"}", sid);
        return 0;
    }

    if (!strcmp(action, "scroll")) {
        const char *dir = json_str(args, "direction", "down");
        int amount = (int)json_i64(args, "amount", 3);
        if (amount < 1) amount = 1;
        if (amount > 50) amount = 50;
        const char *btn = !strcmp(dir, "up") ? "button4" :
                          !strcmp(dir, "left") ? "button6" :
                          !strcmp(dir, "right") ? "button7" : "button5";
        Buf cmd_out; buf_init(&cmd_out);
        char cmd_str[256];
        char *argv[] = { "swaymsg", cmd_str, NULL };
        int code = -1;
        double x = 0, y = 0;
        if (screen_json_has_num(args, "x", &x) && screen_json_has_num(args, "y", &y)) {
            snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor set %d %d", (int)llround(x), (int)llround(y));
            (void)linux_run_swaymsg(swaysock, argv, &cmd_out, &code);
        }
        for (int i = 0; i < amount; i++) {
            snprintf(cmd_str, sizeof(cmd_str), "seat seat0 cursor press %s, seat seat0 cursor release %s", btn, btn);
            if (linux_run_swaymsg(swaysock, argv, &cmd_out, &code) != 0 || code != 0) {
                screen_json_err(out, "swaymsg scroll failed: %s", cmd_out.data ? cmd_out.data : "");
                buf_free(&cmd_out); return -1;
            }
        }
        buf_free(&cmd_out);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"scroll\",\"direction\":", sid);
        bs_jstr(out, dir); buf_printf(out, ",\"amount\":%d}", amount);
        return 0;
    }

    if (!strcmp(action, "type") || !strcmp(action, "key") || !strcmp(action, "hotkey")) {
        char *argv[32];
        char kbuf[32], toks[8][32];
        size_t argc = 0;
        argv[argc++] = "wtype";
        if (!strcmp(action, "type")) {
            const char *text = json_str(args, "text", NULL);
            if (!text) return screen_json_err(out, "type requires text");
            argv[argc++] = "--";
            argv[argc++] = (char *)text;
        } else if (!strcmp(action, "key")) {
            const char *key = json_str(args, "key", NULL);
            if (!key || !key[0]) return screen_json_err(out, "key requires key");
            argv[argc++] = "-k";
            argv[argc++] = (char *)linux_map_key(key, kbuf, sizeof(kbuf));
        } else {
            size_t nt = screen_split_hotkey(args, toks, 8);
            if (nt == 0) return screen_json_err(out, "hotkey requires hotkey string or keys array");
            for (size_t i = 0; i + 1 < nt && argc + 2 < 30; i++) {
                argv[argc++] = "-M";
                argv[argc++] = (char *)linux_map_mod(toks[i]);
            }
            argv[argc++] = "-k";
            argv[argc++] = (char *)linux_map_key(toks[nt - 1], kbuf, sizeof(kbuf));
        }
        argv[argc] = NULL;
        Buf cmd_out; buf_init(&cmd_out);
        int code = -1;
        int rc = linux_run_wtype(wayland, argv, &cmd_out, &code);
        if (rc != 0 || code != 0) {
            screen_json_err(out, "wtype %s failed: %s", action, cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"%s\"}", sid, action);
        return 0;
    }

    if (!strcmp(action, "windows")) {
        Arena a; arena_init(&a, 4096);
        Json *warr = NULL;
        size_t wcnt = linux_count_windows(swaysock, &a, &warr);
        Json *res = json_new_obj(&a);
        json_obj_set(&a, res, "ok", json_new_bool(&a, true));
        json_obj_set(&a, res, "screen_id", json_new_str(&a, sid));
        json_obj_set(&a, res, "windows_count", json_new_num(&a, (double)wcnt));
        json_obj_set(&a, res, "windows", warr);
        buf_clear(out); json_write(out, res);
        arena_free(&a);
        return 0;
    }

    if (!strcmp(action, "focus")) {
        int64_t wid = json_i64(args, "window_id", 0);
        if (wid <= 0) wid = json_i64(args, "id", 0);
        if (wid <= 0) return screen_json_err(out, "focus requires window_id (or id)");
        char cmd_str[128];
        snprintf(cmd_str, sizeof(cmd_str), "[con_id=%lld] focus", (long long)wid);
        Buf cmd_out; buf_init(&cmd_out);
        char *argv[] = { "swaymsg", cmd_str, NULL };
        int code = -1;
        int rc = linux_run_swaymsg(swaysock, argv, &cmd_out, &code);
        if (rc != 0 || code != 0) {
            screen_json_err(out, "swaymsg focus failed: %s", cmd_out.data ? cmd_out.data : "");
            buf_free(&cmd_out); return -1;
        }
        buf_free(&cmd_out);
        buf_clear(out);
        buf_printf(out, "{\"ok\":true,\"screen_id\":\"%s\",\"action\":\"focus\",\"window_id\":%lld}",
                   sid, (long long)wid);
        return 0;
    }

    return screen_json_err(out, "unknown screen action '%s'", action);
}

#endif /* __linux__ */
