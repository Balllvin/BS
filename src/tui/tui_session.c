#include "bs_agent.h"

/* ---------- Image Path & Clipboard Handling ---------- */

bool tui_is_img_ext_n(const char *p, size_t n) {
    if (!p) return false;
    static const char *const ex[] = {".png",".jpg",".jpeg",".webp",".gif",".pdf"};
    for (size_t i = 0; i < 6; i++) { size_t el = strlen(ex[i]); if (n >= el && strncasecmp(p + n - el, ex[i], el) == 0) return true; }
    return false;
}

bool tui_is_img_ext(const char *p) { return p && tui_is_img_ext_n(p, strlen(p)); }

static int hex_val(char c) {
    return (c >= '0' && c <= '9') ? c - '0' : (c >= 'a' && c <= 'f') ? c - 'a' + 10 : (c >= 'A' && c <= 'F') ? c - 'A' + 10 : -1;
}

void tui_clean_path_token(const char *raw, size_t raw_len, const char *cwd, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!raw || !raw_len) return;
    while (raw_len > 0 && isspace((unsigned char)*raw)) { raw++; raw_len--; }
    while (raw_len > 0 && isspace((unsigned char)raw[raw_len - 1])) raw_len--;
    if (!raw_len) return;
    bool single_q = false;
    if (raw_len >= 2 && ((raw[0] == '\'' && raw[raw_len - 1] == '\'') || (raw[0] == '"' && raw[raw_len - 1] == '"'))) {
        single_q = (raw[0] == '\''); raw++; raw_len -= 2;
    }
    Buf u; buf_init(&u);
    for (size_t i = 0; i < raw_len; ) {
        if (!single_q && raw[i] == '\\' && i + 1 < raw_len) { buf_push_c(&u, raw[i + 1]); i += 2; }
        else buf_push_c(&u, raw[i++]);
    }
    const char *s = u.data ? u.data : ""; size_t sl = u.len; bool is_uri = false;
    if (sl >= 17 && !strncasecmp(s, "file://localhost/", 17)) { s += 16; sl -= 16; is_uri = true; }
    else if (sl >= 8 && !strncasecmp(s, "file:///", 8)) { s += 7; sl -= 7; is_uri = true; }
    Buf dec; buf_init(&dec);
    if (is_uri) {
        for (size_t i = 0; i < sl; ) {
            if (s[i] == '%' && i + 2 < sl && hex_val(s[i + 1]) >= 0 && hex_val(s[i + 2]) >= 0) {
                buf_push_c(&dec, (char)((hex_val(s[i + 1]) << 4) | hex_val(s[i + 2]))); i += 3;
            } else buf_push_c(&dec, s[i++]);
        }
        s = dec.data ? dec.data : ""; sl = dec.len;
    }
    if (sl >= 2 && s[0] == '~' && s[1] == '/') { const char *h = getenv("HOME"); tui_join_cwd(out, cap, h ? h : "", s + 2); }
    else if (sl == 1 && s[0] == '~') { const char *h = getenv("HOME"); snprintf(out, cap, "%s", h ? h : ""); }
    else tui_join_cwd(out, cap, cwd, s);
    buf_free(&dec); buf_free(&u);
}

static size_t scan_shell_token(const char *s, size_t len, size_t start) {
    size_t j = start; char q = 0;
    while (j < len) {
        char c = s[j];
        if (q) { if (q == '"' && c == '\\' && j + 1 < len) { j += 2; continue; } if (c == q) q = 0; j++; }
        else { if (c == '\\' && j + 1 < len) { j += 2; continue; } if (c == '\'' || c == '"') { q = c; j++; continue; } if (isspace((unsigned char)c)) break; j++; }
    }
    return j;
}

static bool attach_loaded_image(TuiState *t, const ImageAttachment *att) {
    ImageAttachment *np = (ImageAttachment *)realloc(t->pending_imgs, (t->n_pending_imgs + 1) * sizeof(ImageAttachment));
    if (!np) return false;
    t->pending_imgs = np; t->pending_imgs[t->n_pending_imgs++] = *att;
    return true;
}

bool tui_try_attach_image_paths(TuiState *t, const char *text, size_t len) {
    if (!text || !len) return false;
    char **paths = NULL; size_t np = 0, cap = 0, i = 0;
    while (i < len) {
        while (i < len && isspace((unsigned char)text[i])) i++;
        if (i >= len) break;
        size_t j = scan_shell_token(text, len, i), tlen = j - i; const char *tok = text + i;
        if (tlen > 1 && tok[0] == '@') { tok++; tlen--; }
        char full[PATH_MAX]; tui_clean_path_token(tok, tlen, t->s->tctx.cwd, full, sizeof(full));
        struct stat st;
        if (!tui_is_img_ext(full) || stat(full, &st) != 0 || !S_ISREG(st.st_mode)) { str_list_free(paths, np); return false; }
        if (np == cap) { cap = cap ? cap * 2 : 4; paths = (char **)realloc(paths, cap * sizeof(char *)); }
        paths[np++] = bs_strdup(full); i = j;
    }
    if (np == 0) { free(paths); return false; }
    size_t added = 0; char last_err[128] = "";
    for (size_t k = 0; k < np; k++) {
        ImageAttachment att; char err[128] = "";
        if (load_image_attachment(paths[k], &att, err, sizeof(err)) == 0) {
            if (attach_loaded_image(t, &att)) added++; else image_attachment_free(&att);
        } else if (err[0]) snprintf(last_err, sizeof(last_err), "%s", err);
    }
    str_list_free(paths, np);
    if (added > 0) {
        size_t n_img = 0, n_pdf = 0; char noun[64], msg[80];
        tui_count_attach_kinds(t->pending_imgs + t->n_pending_imgs - added, added, &n_img, &n_pdf);
        tui_format_attach_noun(n_img, n_pdf, false, noun, sizeof(noun));
        snprintf(msg, sizeof(msg), "attached %s", noun); tui_add_notice(t, msg, 0); return true;
    }
    if (last_err[0]) tui_add_notice(t, last_err, 1);
    return false;
}

void tui_extract_prompt_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n) {
    buf_clear(out_txt);
    size_t len = in ? strlen(in) : 0;
    for (size_t i = 0; i < len; ) {
        if (isspace((unsigned char)in[i])) { buf_push_c(out_txt, in[i++]); continue; }
        size_t j = scan_shell_token(in, len, i), tlen = j - i; const char *tok = in + i;
        bool had_at = (tlen > 1 && tok[0] == '@'); if (had_at) { tok++; tlen--; }
        bool looks_path = had_at || tok[0] == '/' || tok[0] == '~' || tok[0] == '\'' || tok[0] == '"' ||
                          (tlen >= 2 && tok[0] == '.' && tok[1] == '/') ||
                          (tlen >= 3 && tok[0] == '.' && tok[1] == '.' && tok[2] == '/') ||
                          (tlen >= 7 && !strncasecmp(tok, "file://", 7));
        if (looks_path || tui_is_img_ext_n(tok, tlen)) {
            char full[PATH_MAX]; tui_clean_path_token(tok, tlen, t->s->tctx.cwd, full, sizeof(full));
            struct stat st; ImageAttachment att; char err[128];
            if (tui_is_img_ext(full) && stat(full, &st) == 0 && S_ISREG(st.st_mode) &&
                load_image_attachment(full, &att, err, sizeof(err)) == 0) {
                *out_imgs = (ImageAttachment *)realloc(*out_imgs, (*out_n + 1) * sizeof(ImageAttachment));
                (*out_imgs)[(*out_n)++] = att;
                i = j; while (i < len && (in[i] == ' ' || in[i] == '\t')) i++; continue;
            }
        }
        buf_push(out_txt, in + i, j - i); i = j;
    }
    if (out_txt->data) trim_ascii(out_txt->data);
    out_txt->len = out_txt->data ? strlen(out_txt->data) : 0;
}

static bool is_valid_utf8(const char *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        size_t n = (c >= 0xC2 && c <= 0xDF) ? 2 : (c >= 0xE0 && c <= 0xEF) ? 3 : (c >= 0xF0 && c <= 0xF4) ? 4 : 0;
        if (!n || i + n > len) return false;
        for (size_t k = 1; k < n; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) return false;
        if (n == 3 && ((c == 0xE0 && (unsigned char)s[i + 1] < 0xA0) || (c == 0xED && (unsigned char)s[i + 1] > 0x9F))) return false;
        if (n == 4 && ((c == 0xF0 && (unsigned char)s[i + 1] < 0x90) || (c == 0xF4 && (unsigned char)s[i + 1] > 0x8F))) return false;
        i += n;
    }
    return true;
}

static int run_clip_proc(char *const argv[], const char *out_path, Buf *out_buf, int timeout_ms) {
    int pfd[2] = {-1, -1};
    if (out_buf && pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { if (out_buf) { close(pfd[0]); close(pfd[1]); } return -1; }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            if (dn != STDIN_FILENO) dup2(dn, STDIN_FILENO);
            if (dn != STDERR_FILENO) dup2(dn, STDERR_FILENO);
            if (!out_path && !out_buf && dn != STDOUT_FILENO) dup2(dn, STDOUT_FILENO);
            if (dn != STDIN_FILENO && dn != STDOUT_FILENO && dn != STDERR_FILENO) close(dn);
        }
        if (out_buf) { close(pfd[0]); if (pfd[1] != STDOUT_FILENO) { dup2(pfd[1], STDOUT_FILENO); close(pfd[1]); } }
        else if (out_path) {
            int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd < 0) _exit(127);
            if (fd != STDOUT_FILENO) { dup2(fd, STDOUT_FILENO); close(fd); }
        }
        execvp(argv[0], argv); _exit(127);
    }
    uint64_t deadline = now_ms() + (uint64_t)timeout_ms; bool timed_out = false;
    if (out_buf) {
        close(pfd[1]); int fl = fcntl(pfd[0], F_GETFL, 0); if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
        for (;;) {
            uint64_t now = now_ms(); if (now >= deadline) { timed_out = true; break; }
            struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
            int pr = poll(&pf, 1, (int)(deadline - now));
            if (pr < 0) { if (errno == EINTR) continue; break; }
            if (pr == 0) { timed_out = true; break; }
            char tmp[4096]; ssize_t r = read(pfd[0], tmp, sizeof(tmp));
            if (r > 0) { if (out_buf->len + (size_t)r > 4 * 1024 * 1024) { timed_out = true; break; } buf_push(out_buf, tmp, (size_t)r); }
            else if (r == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) break;
        }
        close(pfd[0]);
    }
    int st = -1;
    for (;;) {
        if (timed_out) { kill(pid, SIGKILL); while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {} return -1; }
        pid_t w = waitpid(pid, &st, WNOHANG);
        if (w == pid) break;
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (now_ms() >= deadline) { timed_out = true; continue; }
        poll(NULL, 0, 10);
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}

static bool try_paste_text_cmd(TuiState *t, char *const argv[]) {
    Buf txt; buf_init(&txt);
    int rc = run_clip_proc(argv, NULL, &txt, 2000);
    bool ok = (rc == 0 && txt.len > 0 && is_valid_utf8(txt.data, txt.len));
    if (ok) tui_handle_paste(t, txt.data, txt.len);
    buf_free(&txt); return ok;
}

void tui_attach_clipboard_or_text(TuiState *t) {
    char tmp[128]; snprintf(tmp, sizeof(tmp), "/tmp/bscode-clip-%d-%llu.img", (int)getpid(), (unsigned long long)now_ms()); unlink(tmp);
#ifdef __APPLE__
    char script[512];
    snprintf(script, sizeof(script),
             "try\nset d to the clipboard as \xc2\xab" "class PNGf\xc2\xbb\n"
             "set f to open for access POSIX file \"%s\" with write permission\nwrite d to f\nclose access f\n"
             "on error\ntry\nset d to the clipboard as \xc2\xab" "class JPEG\xc2\xbb\n"
             "set f to open for access POSIX file \"%s\" with write permission\nwrite d to f\nclose access f\n"
             "on error\nerror \"no_img\"\nend try\nend try", tmp, tmp);
    char *osa_argv[] = {"osascript", "-e", script, NULL}; struct stat fst;
    if (run_clip_proc(osa_argv, NULL, NULL, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
        ImageAttachment att; char err[128] = ""; int lrc = load_image_attachment(tmp, &att, err, sizeof(err)); unlink(tmp);
        if (lrc == 0 && attach_loaded_image(t, &att)) tui_add_notice(t, "attached image", 0);
        else { if (lrc == 0) image_attachment_free(&att); tui_add_notice(t, err[0] ? err : "image load failed", 1); }
        return;
    }
    unlink(tmp); char *pb_argv[] = {"pbpaste", NULL};
    if (try_paste_text_cmd(t, pb_argv)) return;
#else
    char *const img_cmds[][8] = {
        {"wl-paste","--type","image/png",NULL}, {"wl-paste","--type","image/jpeg",NULL},
        {"wl-paste","--type","image/webp",NULL}, {"wl-paste","--type","image/gif",NULL},
        {"xclip","-selection","clipboard","-t","image/png","-o",NULL}, {"xclip","-selection","clipboard","-t","image/jpeg","-o",NULL},
    };
    for (size_t i = 0; i < sizeof(img_cmds) / sizeof(img_cmds[0]); i++) {
        unlink(tmp); struct stat fst;
        if (run_clip_proc(img_cmds[i], tmp, NULL, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
            ImageAttachment att; char err[128] = ""; int lrc = load_image_attachment(tmp, &att, err, sizeof(err));
            if (lrc == 0 && attach_loaded_image(t, &att)) { unlink(tmp); tui_add_notice(t, "attached image", 0); return; }
            if (lrc == 0) image_attachment_free(&att);
        }
        unlink(tmp);
    }
    char *wl_txt[] = {"wl-paste", "--no-newline", NULL}, *xc_txt[] = {"xclip", "-selection", "clipboard", "-o", NULL};
    if (try_paste_text_cmd(t, wl_txt) || try_paste_text_cmd(t, xc_txt)) return;
#endif
    tui_add_notice(t, "clipboard empty", 1);
}

/* ---------- Session Load, Reset, Resume & Queue ---------- */

static void append_json_text(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    if (c->kind != J_ARR) return;
    for (size_t i = 0; i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i]; const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "text") || !strcmp(ct, "input_text") || !strcmp(ct, "output_text")) {
            const char *tx = json_str(it, "text", NULL); if (tx && *tx) buf_puts(out, tx);
        }
    }
}

static void push_loaded_tool(TuiState *t, const char *id, const char *name, const char *args_s) {
    const char *nm = (name && *name) ? name : "tool";
    if (!strcmp(nm, "subagent") || !strncmp(nm, "subagent_", 9)) { tui_subagent_record_loaded(t, id, nm, args_s); return; }
    Entry *te = tui_push_entry(t, ENT_TOOL); snprintf(te->name, sizeof(te->name), "%s", nm);
    if (args_s && *args_s) tui_format_tool_summary(args_s, te->summary, sizeof(te->summary));
    te->ok = true; te->running = false;
}

static void push_loaded_asst(TuiState *t, const Json *c, const Json *tcs, const char *rc_str) {
    Buf th; buf_init(&th);
    if (c && c->kind == J_ARR) {
        for (size_t i = 0; i < c->u.arr.len; i++) {
            const Json *it = c->u.arr.items[i];
            if (!strcmp(json_str(it, "type", ""), "thinking")) {
                const char *s = json_str(it, "thinking", NULL); if (!s || !*s) s = json_str(it, "text", NULL);
                if (s && *s) { if (th.len) buf_push_c(&th, '\n'); buf_puts(&th, s); }
            }
        }
    }
    if (!th.len && rc_str && *rc_str) buf_puts(&th, rc_str);
    if (th.len) { Entry *te = tui_push_entry(t, ENT_THOUGHT); tui_append_cell_safe(&te->text, th.data, th.len); }
    buf_free(&th);

    Buf tb; buf_init(&tb); append_json_text(c, &tb);
    if (tb.len) { Entry *e = tui_push_entry(t, ENT_ASST); tui_append_cell_safe(&e->text, tb.data, tb.len); }
    buf_free(&tb);

    bool pushed_tool = false;
    if (c && c->kind == J_ARR) {
        for (size_t i = 0; i < c->u.arr.len; i++) {
            const Json *it = c->u.arr.items[i]; const char *ct = json_str(it, "type", "");
            if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
                const char *nm = json_str(it, "name", json_str(it, "toolName", "tool"));
                const char *id = json_str(it, "id", json_str(it, "toolCallId", ""));
                const Json *av = json_get(it, "arguments"); if (!av) av = json_get(it, "input");
                Buf ab; buf_init(&ab);
                if (av && av->kind == J_STR && av->u.str.s) buf_puts(&ab, av->u.str.s); else if (av) json_write(&ab, av);
                push_loaded_tool(t, id, nm, ab.data); buf_free(&ab); pushed_tool = true;
            }
        }
    }
    if (!pushed_tool && tcs && tcs->kind == J_ARR) {
        for (size_t i = 0; i < tcs->u.arr.len; i++) {
            const Json *tc = tcs->u.arr.items[i], *fn = json_get(tc, "function");
            push_loaded_tool(t, json_str(tc, "id", ""), fn ? json_str(fn, "name", "tool") : json_str(tc, "name", "tool"),
                             fn ? json_str(fn, "arguments", "") : json_str(tc, "arguments", ""));
        }
    }
}

static void push_loaded_tool_result(TuiState *t, const char *tcid, const Json *c, bool is_err) {
    Buf tb; buf_init(&tb); append_json_text(c, &tb);
    if (tui_subagent_apply_loaded_result(t, tcid, tb.data ? tb.data : "", is_err)) { buf_free(&tb); return; }
    if (tb.len) {
        Entry *te = (t->n_entries && t->entries[t->n_entries - 1].kind == ENT_TOOL && t->entries[t->n_entries - 1].text.len == 0)
            ? &t->entries[t->n_entries - 1] : tui_push_entry(t, ENT_TOOL);
        if (!te->name[0]) snprintf(te->name, sizeof(te->name), "tool");
        te->running = false; te->ok = !is_err;
        if (tb.len > MAX_TOOL_OUTPUT) { tui_append_cell_safe(&te->text, tb.data, MAX_TOOL_OUTPUT); buf_printf(&te->text, "\n... [truncated %zu bytes]", tb.len - MAX_TOOL_OUTPUT); }
        else tui_append_cell_safe(&te->text, tb.data, tb.len);
    }
    buf_free(&tb);
}

static void queue_clear_mem(TuiState *t) { str_list_free(t->queue, t->n_queue); t->queue = NULL; t->n_queue = 0; t->editing_queue_idx = -1; }

void tui_queue_persist(TuiState *t) {
    if (!t || !t->s || t->s->no_session || !t->s->session_file[0]) return;
    Buf ev; buf_init(&ev); buf_puts(&ev, "{\"items\":[");
    for (size_t i = 0; i < t->n_queue; i++) {
        if (i) buf_push_c(&ev, ',');
        buf_push_c(&ev, '"'); json_escape_append(&ev, t->queue[i] ? t->queue[i] : "", t->queue[i] ? strlen(t->queue[i]) : 0); buf_push_c(&ev, '"');
    }
    buf_puts(&ev, "]}"); session_append_event(t->s->session_file, ++t->s->seq, "session/queue", ev.data); buf_free(&ev);
}

static void restore_queue_from_json(TuiState *t, const Json *items) {
    queue_clear_mem(t);
    if (!items || items->kind != J_ARR) return;
    for (size_t i = 0; i < items->u.arr.len; i++) {
        const Json *it = items->u.arr.items[i];
        if (it && it->kind == J_STR && it->u.str.s && it->u.str.s[0]) {
            char **nq = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *));
            if (!nq) break;
            t->queue = nq; t->queue[t->n_queue++] = bs_strdup(it->u.str.s);
        }
    }
}

int tui_load_entry_cb(const char *line, size_t len, void *ctx) {
    TuiState *t = (TuiState *)ctx; Arena a; arena_init(&a, 2048);
    Json *ev = json_parse(&a, line, len, NULL, 0);
    if (ev && ev->kind == J_OBJ) {
        const char *tp = json_str(ev, "type", ""); const Json *d = json_get(ev, "data");
        if (!strcmp(tp, "user/message") && d) {
            const Json *src = json_get(d, "source"), *msg = json_get(d, "message"), *c = NULL;
            if (src) { if (!strcmp(json_str(src, "kind", ""), "user")) { c = json_get(d, "content"); if (!c && msg) c = json_get(msg, "content"); } }
            else if (msg) { if (!strcmp(json_str(msg, "role", "user"), "user")) c = json_get(msg, "content"); }
            else if (!strcmp(json_str(d, "role", "user"), "user")) c = json_get(d, "content");
            Buf tb; buf_init(&tb); append_json_text(c, &tb);
            if (tb.len) { Entry *e = tui_push_entry(t, ENT_USER); tui_append_cell_safe(&e->text, tb.data, tb.len); }
            else if (c) { Entry *e = tui_push_entry(t, ENT_USER); buf_puts(&e->text, "[attached media]"); }
            buf_free(&tb);
        } else if (!strcmp(tp, "assistant/message") && d) {
            const Json *msg = json_get(d, "message");
            const char *rc = msg ? json_str(msg, "reasoning_content", NULL) : NULL; if (!rc) rc = json_str(d, "reasoning_content", NULL);
            push_loaded_asst(t, msg ? json_get(msg, "content") : json_get(d, "content"), msg ? json_get(msg, "tool_calls") : json_get(d, "tool_calls"), rc);
        } else if (!strcmp(tp, "tool/result") && d) {
            const Json *msg = json_get(d, "message"), *src = msg ? msg : d;
            push_loaded_tool_result(t, json_str(src, "toolCallId", json_str(src, "tool_call_id", NULL)), json_get(src, "content"), json_bool(src, "isError", false));
        } else if (!strcmp(tp, "turn/end") && d) {
            const Json *rsn = json_get(d, "reason");
            if (strcmp(json_str(rsn, "kind", "completed"), "completed") != 0) {
                const char *emsg = json_str(rsn, "message", NULL), *ecode = json_str(rsn, "code", NULL);
                int64_t tn = json_i64(d, "turn", 0); char fb[256];
                if (emsg && *emsg) tui_add_notice(t, emsg, 2);
                else if (ecode && *ecode) { snprintf(fb, sizeof(fb), "Turn %lld error: %s", (long long)tn, ecode); tui_add_notice(t, fb, 2); }
                else if (tn > 0) { snprintf(fb, sizeof(fb), "Turn %lld ended with an error", (long long)tn); tui_add_notice(t, fb, 2); }
                else tui_add_notice(t, "Turn ended with an error", 2);
            }
        } else if (!strcmp(tp, "turn/error") && d) tui_add_notice(t, json_str(d, "message", json_str(d, "error", "Turn ended with an error")), 2);
        else if (!strcmp(tp, "session/queue") && d) restore_queue_from_json(t, json_get(d, "items"));
        else if (!*tp) {
            const char *role = json_str(ev, "role", ""); const Json *c = json_get(ev, "content");
            if (!strcmp(role, "user") && c) {
                Buf tb; buf_init(&tb); append_json_text(c, &tb);
                if (tb.len) { Entry *e = tui_push_entry(t, ENT_USER); tui_append_cell_safe(&e->text, tb.data, tb.len); }
                buf_free(&tb);
            } else if (!strcmp(role, "assistant")) push_loaded_asst(t, c, json_get(ev, "tool_calls"), json_str(ev, "reasoning_content", NULL));
            else if (!strcmp(role, "tool") && c) push_loaded_tool_result(t, json_str(ev, "toolCallId", json_str(ev, "tool_call_id", NULL)), c, json_bool(ev, "isError", false));
        }
    }
    arena_free(&a); return 0;
}

void tui_reset_fresh_session(TuiState *t, const char *notice) {
    AgentSession *s = t->s;
    for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history); s->history = NULL; s->n_history = s->cap_history = 0;
    s->seq = 0; s->total_in = 0; s->total_out = 0; s->turns = 0;
    memset(&s->last_stats, 0, sizeof(s->last_stats)); free(s->tctx.todos_json); s->tctx.todos_json = NULL;
    tui_entries_clear(t); queue_clear_mem(t); t->scroll_from_bottom = 0;
    if (!s->no_session) {
        gen_uuid_v4(s->session_id);
        session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model, mode_id_name(s->tctx.mode), "tui", NULL, 0, s->session_file, sizeof(s->session_file));
    }
    if (notice) tui_add_notice(t, notice, 0);
}

void tui_resume_session_id(TuiState *t, const char *sid) {
    AgentSession *s = t->s; SessionMeta meta; char target_cwd[PATH_MAX];
    snprintf(target_cwd, sizeof(target_cwd), "%s", s->tctx.cwd);
    if (session_find(sid, s->tctx.cwd, &meta) == 0 && meta.cwd[0]) {
        struct stat st; if (stat(meta.cwd, &st) == 0 && S_ISDIR(st.st_mode)) snprintf(target_cwd, sizeof(target_cwd), "%s", meta.cwd);
    }
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, target_cwd, true); config_apply_env(&cfg);
    AgentSession tmp; int rc = agent_start(&tmp, &cfg, target_cwd, sid, false, false); config_free(&cfg);
    if (rc != 0) { tui_add_notice(t, "resume failed", 2); return; }
    char *ex = s->extra_rules ? bs_strdup(s->extra_rules) : NULL, *ac = s->allowed_tools_csv ? bs_strdup(s->allowed_tools_csv) : NULL, *dc = s->disallowed_tools_csv ? bs_strdup(s->disallowed_tools_csv) : NULL;
    bool dws = s->disable_web_search; agent_event_cb ev_cb = s->ev_cb; approval_fn app_cb = s->tctx.approve_cb;
    agent_shutdown(s); *s = tmp; t->s = s; s->tctx.cfg = &s->cfg;
    s->extra_rules = ex; s->allowed_tools_csv = ac; s->disallowed_tools_csv = dc; s->disable_web_search = dws;
    s->ev_cb = ev_cb; s->ev_ctx = t; s->tctx.approve_cb = app_cb; s->tctx.approve_ctx = t;
    s->tctx.cancel_flag = t->cancel_ptr; s->tctx.bg_flag = t->bg_ptr;
    tui_tildify_path(s->tctx.cwd, t->cwd_disp, sizeof(t->cwd_disp)); tui_refresh_git_branch(t);
    tui_entries_clear(t); queue_clear_mem(t);
    if (s->session_file[0]) session_stream_events(s->session_file, tui_load_entry_cb, t);
    t->scroll_from_bottom = 0; tui_add_notice(t, "resumed session", 0);
}

void tui_begin_edit_queued(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return;
    char *txt = bs_strdup(t->queue[idx]); tui_queue_remove(t, idx); buf_clear(&t->prompt);
    if (txt) { buf_puts(&t->prompt, txt); free(txt); }
    t->cursor = t->prompt.len; t->prompt_scroll = 0; t->desired_col = -1; t->hist_idx = -1;
    t->editing_queue_idx = (int64_t)idx; t->focus = 0;
    tui_rebuild_dropdown(t); tui_set_toast(t, "editing queued prompt (Enter re-queues in place)");
}

void tui_cancel_queued(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return;
    free(t->queue[idx]);
    if (idx + 1 < t->n_queue) memmove(&t->queue[idx], &t->queue[idx + 1], (t->n_queue - idx - 1) * sizeof(char *));
    if (--t->n_queue == 0) { free(t->queue); t->queue = NULL; }
    if (t->editing_queue_idx >= 0) {
        if ((int64_t)idx < t->editing_queue_idx) t->editing_queue_idx--;
        if (t->editing_queue_idx > (int64_t)t->n_queue) t->editing_queue_idx = (int64_t)t->n_queue;
    }
    tui_queue_persist(t); tui_set_toast(t, "cancelled queued prompt");
}

size_t tui_picker_filtered_indices(const Modal *m, size_t *out, size_t cap) {
    if (!m || !out || cap == 0) return 0;
    size_t n = 0; bool filtering = m->searchable && m->input.len > 0;
    for (size_t i = 0; i < m->n_items && n < cap; i++) {
        const PickItem *it = &m->items[i];
        if (it->group || (filtering && ((it->value && !strcmp(it->value, "__custom_model")) ||
                                        !tui_tokens_match(it->label, it->hint, it->value, m->input.data)))) continue;
        out[n++] = i;
    }
    return n;
}

void tui_exec_picker_selection(TuiState *t, ModalAct act, const char *act_arg, char *val) {
    if (!*val) return;
    bool so = !strcmp(act_arg, "session"), pr = !strcmp(act_arg, "project");
    if (act == ACT_MODE || act == ACT_CYCLE_ALWAYS) {
        if (!strcmp(val, "cancel")) { if (act == ACT_CYCLE_ALWAYS) tui_set_cfg(t, "permission_mode", "ask", !so, false, NULL); }
        else tui_set_cfg(t, "permission_mode", val, !so, false, NULL);
    } else if (act == ACT_MODEL) {
        if (!strcmp(val, "__custom_model")) tui_open_input_modal(t, ACT_MODEL_CUSTOM, "Custom model id", NULL, "provider:model or model id \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, act_arg);
        else tui_set_cfg(t, "default_model", val, !so, false, NULL);
    } else if (act == ACT_PROVIDER) tui_set_cfg(t, "provider", val, true, false, NULL);
    else if (act == ACT_RESUME) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else tui_resume_session_id(t, val);
    } else if (act == ACT_DASH && strcmp(val, "__dash_cur") != 0) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else if (!strcmp(val, "__dash_new")) tui_exec_slash_command(t, "/new");
        else if (!strcmp(val, "__dash_resume")) tui_exec_slash_command(t, "/resume");
        else tui_resume_session_id(t, val);
    } else if (act == ACT_DELETE && !strcmp(val, "yes")) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else { session_delete(t->s->session_id, t->s->tctx.cwd); tui_reset_fresh_session(t, "deleted session"); }
    } else if (act == ACT_LOGOUT && !strcmp(val, "yes")) { remove_api_key(t->s->provider, false); tui_add_notice(t, "removed API key", 0); }
    else if (act == ACT_SETTINGS) {
        if (!strcmp(val, "__settings_json")) { Buf sb; buf_init(&sb); setting_show_all(&t->s->cfg, &sb); tui_open_text_modal(t, "Settings (JSON)", sb.data ? sb.data : "{}"); buf_free(&sb); }
        else if (!strcmp(val, "__max_agents_input")) tui_open_input_modal(t, ACT_MAX_AGENTS, "Max agents", "0 or off = default, 1 = solo (no subagents), >1 = max concurrent.", "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
        else if (!strncmp(val, "__cmd:", 6)) tui_exec_slash_command(t, val + 6);
        else { char *eq = strchr(val, '='); if (eq) { *eq = '\0'; tui_set_cfg(t, val, eq + 1, !so && !pr, pr, NULL); } }
    }
}
