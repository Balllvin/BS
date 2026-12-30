#include "bs_agent.h"

/* ---------- Image Path & Clipboard Handling ---------- */
bool tui_is_img_ext_n(const char *p, size_t n) {
    if (!p) return false;
    static const char *const ex[] = {".png",".jpg",".jpeg",".webp",".gif",".pdf"};
    for (size_t i = 0; i < 6; i++) { size_t el = strlen(ex[i]); if (n >= el && strncasecmp(p + n - el, ex[i], el) == 0) return true; }
    return false;
}
bool tui_is_img_ext(const char *p) { return p && tui_is_img_ext_n(p, strlen(p)); }

void tui_clean_path_token(const char *raw, size_t raw_len, const char *cwd, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0'; if (!raw || !raw_len) return;
    while (raw_len > 0 && isspace((unsigned char)*raw)) { raw++; raw_len--; }
    while (raw_len > 0 && isspace((unsigned char)raw[raw_len - 1])) raw_len--;
    if (!raw_len) return;
    bool sq = (raw_len >= 2 && ((raw[0] == '\'' && raw[raw_len - 1] == '\'') || (raw[0] == '"' && raw[raw_len - 1] == '"')));
    bool single_q = sq && raw[0] == '\''; if (sq) { raw++; raw_len -= 2; }
    Buf u, dec; buf_init(&u); buf_init(&dec);
    for (size_t i = 0; i < raw_len; ) { if (!single_q && raw[i] == '\\' && i + 1 < raw_len) { buf_push_c(&u, raw[i + 1]); i += 2; } else buf_push_c(&u, raw[i++]); }
    const char *s = u.data ? u.data : ""; size_t sl = u.len; bool is_uri = false;
    if (sl >= 17 && !strncasecmp(s, "file://localhost/", 17)) { s += 16; sl -= 16; is_uri = true; }
    else if (sl >= 8 && !strncasecmp(s, "file:///", 8)) { s += 7; sl -= 7; is_uri = true; }
    if (is_uri) {
        for (size_t i = 0; i < sl; ) {
            if (s[i] == '%' && i + 2 < sl && bs_hex_val(s[i + 1]) >= 0 && bs_hex_val(s[i + 2]) >= 0) { buf_push_c(&dec, (char)((bs_hex_val(s[i + 1]) << 4) | bs_hex_val(s[i + 2]))); i += 3; }
            else buf_push_c(&dec, s[i++]);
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
    t->pending_imgs = np; t->pending_imgs[t->n_pending_imgs++] = *att; return true;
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
        if (load_image_attachment(paths[k], &att, err, sizeof(err)) == 0) { if (attach_loaded_image(t, &att)) added++; else image_attachment_free(&att); }
        else if (err[0]) snprintf(last_err, sizeof(last_err), "%s", err);
    }
    str_list_free(paths, np);
    if (added > 0) { size_t ni = 0, npdf = 0; char noun[64], msg[80]; tui_count_attach_kinds(t->pending_imgs + t->n_pending_imgs - added, added, &ni, &npdf); tui_format_attach_noun(ni, npdf, false, noun, sizeof(noun)); snprintf(msg, sizeof(msg), "attached %s", noun); tui_add_notice(t, msg, 0); return true; }
    if (last_err[0]) { tui_add_notice(t, last_err, 1); } return false;
}
void tui_extract_prompt_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n) {
    buf_clear(out_txt); size_t len = in ? strlen(in) : 0;
    for (size_t i = 0; i < len; ) {
        if (isspace((unsigned char)in[i])) { buf_push_c(out_txt, in[i++]); continue; }
        size_t j = scan_shell_token(in, len, i), tlen = j - i; const char *tok = in + i;
        bool had_at = (tlen > 1 && tok[0] == '@'); if (had_at) { tok++; tlen--; }
        bool lp = had_at || tok[0] == '/' || tok[0] == '~' || tok[0] == '\'' || tok[0] == '"' || (tlen >= 2 && tok[0] == '.' && tok[1] == '/') ||
                  (tlen >= 3 && tok[0] == '.' && tok[1] == '.' && tok[2] == '/') || (tlen >= 7 && !strncasecmp(tok, "file://", 7));
        if (lp || tui_is_img_ext_n(tok, tlen)) {
            char full[PATH_MAX]; tui_clean_path_token(tok, tlen, t->s->tctx.cwd, full, sizeof(full));
            struct stat st; ImageAttachment att; char err[128];
            if (tui_is_img_ext(full) && stat(full, &st) == 0 && S_ISREG(st.st_mode) && load_image_attachment(full, &att, err, sizeof(err)) == 0) {
                *out_imgs = (ImageAttachment *)realloc(*out_imgs, (*out_n + 1) * sizeof(ImageAttachment));
                (*out_imgs)[(*out_n)++] = att; i = j; while (i < len && (in[i] == ' ' || in[i] == '\t')) i++; continue;
            }
        }
        buf_push(out_txt, in + i, j - i); i = j;
    }
    if (out_txt->data) { trim_ascii(out_txt->data); } out_txt->len = out_txt->data ? strlen(out_txt->data) : 0;
}
static int run_clip_proc(char *const argv[], const char *out_path, Buf *out_buf, const void *in_d, size_t in_l, int timeout_ms) {
    int pfd[2] = {-1, -1}, ipfd[2] = {-1, -1};
    if (out_buf && pipe(pfd) != 0) return -1;
    if (in_d && pipe(ipfd) != 0) { if (out_buf) { close(pfd[0]); close(pfd[1]); } return -1; }
    pid_t pid = fork();
    if (pid < 0) { if (out_buf) { close(pfd[0]); close(pfd[1]); } if (in_d) { close(ipfd[0]); close(ipfd[1]); } return -1; }
    if (pid == 0) {
        setpgid(0, 0); signal(SIGPIPE, SIG_DFL); int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) { if (!in_d && dn != 0) dup2(dn, 0); if (dn != 2) dup2(dn, 2); if (!out_path && !out_buf && dn != 1) dup2(dn, 1); if (dn > 2) close(dn); }
        if (in_d) { close(ipfd[1]); if (ipfd[0] != 0) { dup2(ipfd[0], 0); close(ipfd[0]); } }
        if (out_buf) { close(pfd[0]); if (pfd[1] != 1) { dup2(pfd[1], 1); close(pfd[1]); } }
        else if (out_path) { int fd = open(out_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600); if (fd < 0) _exit(127); if (fd != 1) { dup2(fd, 1); close(fd); } }
        for (int fd = 3; fd < 256; fd++) close(fd);
        execvp(argv[0], argv); _exit(127);
    }
    uint64_t dl = now_mono_ms() + (uint64_t)timeout_ms; bool to = false;
    int wfd = in_d ? ipfd[1] : -1, rfd = out_buf ? pfd[0] : -1;
    if (in_d) { close(ipfd[0]); fcntl(wfd, F_SETFD, FD_CLOEXEC); int fl = fcntl(wfd, F_GETFL, 0); if (fl >= 0) fcntl(wfd, F_SETFL, fl | O_NONBLOCK); if (!in_l) { close(wfd); wfd = -1; } }
    if (out_buf) { close(pfd[1]); fcntl(rfd, F_SETFD, FD_CLOEXEC); int fl = fcntl(rfd, F_GETFL, 0); if (fl >= 0) fcntl(rfd, F_SETFL, fl | O_NONBLOCK); }
    for (size_t off = 0; !to && (wfd >= 0 || rfd >= 0); ) {
        uint64_t now = now_mono_ms(); if (now >= dl) { to = true; break; }
        struct pollfd pf[2]; nfds_t np = 0; int wi = -1, ri = -1;
        if (wfd >= 0) { wi = (int)np; pf[np++] = (struct pollfd){ .fd = wfd, .events = POLLOUT }; } if (rfd >= 0) { ri = (int)np; pf[np++] = (struct pollfd){ .fd = rfd, .events = POLLIN }; }
        int pr = poll(pf, np, (int)(dl - now));
        if (pr <= 0) { if (pr < 0 && errno == EINTR) continue; if (pr == 0) to = true; break; }
        if (wi >= 0 && pf[wi].revents) {
            bool herr = (pf[wi].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
            ssize_t w = herr ? -1 : write(wfd, (const char *)in_d + off, in_l - off);
            if (w > 0) { off += (size_t)w; if (off >= in_l) { close(wfd); wfd = -1; } }
            else if (herr || (w < 0 && errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { close(wfd); wfd = -1; }
        }
        if (ri >= 0 && pf[ri].revents) {
            char tmp[4096]; ssize_t r = read(rfd, tmp, sizeof(tmp));
            if (r > 0) { if (out_buf->len + (size_t)r > 4 * 1024 * 1024) { to = true; break; } buf_push(out_buf, tmp, (size_t)r); }
            else if (r == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { close(rfd); rfd = -1; }
        }
    }
    if (wfd >= 0) { close(wfd); } if (rfd >= 0) { close(rfd); }
    int st = -1;
    for (;;) {
        if (to) { kill(-pid, SIGKILL); kill(pid, SIGKILL); while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {} return -1; }
        pid_t w = waitpid(pid, &st, WNOHANG); if (w == pid) break; if (w < 0) { if (errno == EINTR) continue; return -1; }
        if (now_mono_ms() >= dl) to = true; else poll(NULL, 0, 10);
    }
    return (WIFEXITED(st) && WEXITSTATUS(st) == 0) ? 0 : -1;
}
bool tui_copy_local_clipboard(const char *data, size_t len) {
    if (!data || !len) return false;
#ifdef __APPLE__
    char *pb[] = {"pbcopy", NULL}; return run_clip_proc(pb, NULL, NULL, data, len, 350) == 0;
#else
    if (getenv("WAYLAND_DISPLAY")) { char *wl[] = {"wl-copy", NULL}; if (run_clip_proc(wl, NULL, NULL, data, len, 350) == 0) return true; }
    if (getenv("DISPLAY")) { char *xc[] = {"xclip","-selection","clipboard","-i",NULL}, *xs[] = {"xsel","--clipboard","--input",NULL}; return run_clip_proc(xc, NULL, NULL, data, len, 350) == 0 || run_clip_proc(xs, NULL, NULL, data, len, 350) == 0; }
    return false;
#endif
}
void tui_copy_to_clipboard(const char *data, size_t len) {
    if (!data || !len) return;
    (void)tui_copy_local_clipboard(data, len);
    if (len <= 131072) {
        Buf b64, osc; buf_init(&b64); buf_init(&osc); b64_encode((const uint8_t *)data, len, &b64);
        bool tm = getenv("TMUX") && !getenv("BS_REMOTE_ACTIVE");
        buf_printf(&osc, tm ? "\x1bPtmux;\x1b\x1b]52;c;%s\x1b\\\x1b\\" : "\x1b]52;c;%s\x1b\\", b64.data ? b64.data : "");
        tui_write_all(STDOUT_FILENO, osc.data, osc.len); buf_free(&osc); buf_free(&b64);
    }
}
static bool try_paste_text_cmd(TuiState *t, char *const argv[]) {
    Buf txt; buf_init(&txt); bool ok = (run_clip_proc(argv, NULL, &txt, NULL, 0, 2000) == 0 && txt.len > 0 && bs_is_valid_utf8(txt.data, txt.len));
    if (ok) { tui_handle_paste(t, txt.data, txt.len); } buf_free(&txt); return ok;
}
void tui_attach_clipboard_or_text(TuiState *t) {
    char dir[] = "/tmp/bscode-clip-XXXXXX", tmp[64];
    if (!mkdtemp(dir)) { tui_add_notice(t, "clipboard temp dir failed", 1); return; }
    snprintf(tmp, sizeof(tmp), "%s/clip.img", dir);
#ifdef __APPLE__
    char script[512];
    snprintf(script, sizeof(script), "try\nset d to the clipboard as \xc2\xab" "class PNGf\xc2\xbb\nset f to open for access POSIX file \"%s\" with write permission\nwrite d to f\nclose access f\non error\ntry\nset d to the clipboard as \xc2\xab" "class JPEG\xc2\xbb\nset f to open for access POSIX file \"%s\" with write permission\nwrite d to f\nclose access f\non error\nerror \"no_img\"\nend try\nend try", tmp, tmp);
    char *osa[] = {"osascript","-e",script,NULL}, *pb[] = {"pbpaste",NULL}; struct stat fst;
    if (run_clip_proc(osa, NULL, NULL, NULL, 0, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
        ImageAttachment att; char err[128] = ""; int lrc = load_image_attachment(tmp, &att, err, sizeof(err)); unlink(tmp); rmdir(dir);
        if (lrc == 0 && attach_loaded_image(t, &att)) tui_add_notice(t, "attached image", 0);
        else { if (lrc == 0) image_attachment_free(&att); tui_add_notice(t, err[0] ? err : "image load failed", 1); }
        return;
    }
    unlink(tmp); rmdir(dir); if (try_paste_text_cmd(t, pb)) return;
#else
    char *const cmds[][8] = {{"wl-paste","--type","image/png",NULL},{"wl-paste","--type","image/jpeg",NULL},{"wl-paste","--type","image/webp",NULL},{"wl-paste","--type","image/gif",NULL},{"xclip","-selection","clipboard","-t","image/png","-o",NULL},{"xclip","-selection","clipboard","-t","image/jpeg","-o",NULL}};
    for (size_t i = 0; i < sizeof(cmds) / sizeof(cmds[0]); i++) {
        unlink(tmp); struct stat fst;
        if (run_clip_proc(cmds[i], tmp, NULL, NULL, 0, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
            ImageAttachment att; char err[128] = ""; int lrc = load_image_attachment(tmp, &att, err, sizeof(err));
            if (lrc == 0 && attach_loaded_image(t, &att)) { unlink(tmp); rmdir(dir); tui_add_notice(t, "attached image", 0); return; }
            if (lrc == 0) image_attachment_free(&att);
        }
        unlink(tmp);
    }
    rmdir(dir);
    char *wl[] = {"wl-paste","--no-newline",NULL}, *xc[] = {"xclip","-selection","clipboard","-o",NULL};
    if (try_paste_text_cmd(t, wl) || try_paste_text_cmd(t, xc)) return;
#endif
    tui_add_notice(t, "clipboard empty", 1);
}

/* ---------- Session Load, Reset, Resume & Queue ---------- */
static void push_loaded_tool(TuiState *t, const char *id, const char *name, const char *args_s) {
    const char *nm = (name && *name) ? name : "tool";
    if (!strcmp(nm, "subagent") || !strncmp(nm, "subagent_", 9)) { tui_subagent_record_loaded(t, id, nm, args_s); return; }
    Entry *te = tui_push_entry(t, ENT_TOOL); snprintf(te->name, sizeof(te->name), "%s", nm);
    if (args_s && *args_s) tui_format_tool_summary(args_s, te->summary, sizeof(te->summary));
    te->ok = true; te->running = false;
}
static void push_loaded_asst(TuiState *t, const Json *c, const Json *tcs, const char *rc_str) {
    Buf th, tb; buf_init(&th); buf_init(&tb);
    if (c && c->kind == J_ARR) for (size_t i = 0; i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i];
        if (!strcmp(json_str(it, "type", ""), "thinking")) { const char *s = json_str(it, "thinking", NULL); if (!s || !*s) s = json_str(it, "text", NULL); if (s && *s) { if (th.len) buf_push_c(&th, '\n'); buf_puts(&th, s); } }
    }
    if (!th.len && rc_str && *rc_str) buf_puts(&th, rc_str);
    if (th.len) { Entry *te = tui_push_entry(t, ENT_THOUGHT); tui_append_cell_safe(&te->text, th.data, th.len); }
    bs_sess_text_of_json(c, &tb);
    if (tb.len) { Entry *e = tui_push_entry(t, ENT_ASST); tui_append_cell_safe(&e->text, tb.data, tb.len); }
    buf_free(&th); buf_free(&tb); bool pt = false;
    if (c && c->kind == J_ARR) for (size_t i = 0; i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i]; const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
            const Json *av = json_get(it, "arguments"); if (!av) av = json_get(it, "input");
            Buf ab; buf_init(&ab); if (av && av->kind == J_STR && av->u.str.s) buf_puts(&ab, av->u.str.s); else if (av) json_write(&ab, av);
            push_loaded_tool(t, json_str(it, "id", json_str(it, "toolCallId", "")), json_str(it, "name", json_str(it, "toolName", "tool")), ab.data);
            buf_free(&ab); pt = true;
        }
    }
    if (!pt && tcs && tcs->kind == J_ARR) for (size_t i = 0; i < tcs->u.arr.len; i++) {
        const Json *tc = tcs->u.arr.items[i], *fn = json_get(tc, "function");
        push_loaded_tool(t, json_str(tc, "id", ""), fn ? json_str(fn, "name", "tool") : json_str(tc, "name", "tool"), fn ? json_str(fn, "arguments", "") : json_str(tc, "arguments", ""));
    }
}
static void push_loaded_tool_result(TuiState *t, const char *tcid, const Json *c, bool is_err) {
    Buf tb; buf_init(&tb); bs_sess_text_of_json(c, &tb);
    if (tui_subagent_apply_loaded_result(t, tcid, tb.data ? tb.data : "", is_err)) { buf_free(&tb); return; }
    if (tb.len) {
        Entry *te = (t->n_entries && t->entries[t->n_entries - 1].kind == ENT_TOOL && !t->entries[t->n_entries - 1].text.len) ? &t->entries[t->n_entries - 1] : tui_push_entry(t, ENT_TOOL);
        if (!te->name[0]) snprintf(te->name, sizeof(te->name), "tool");
        te->running = false; te->ok = !is_err; tui_append_trunc(&te->text, tb.data, tb.len);
    }
    buf_free(&tb);
}
static void queue_clear_mem(TuiState *t) { str_list_free(t->queue, t->n_queue); t->queue = NULL; t->n_queue = 0; t->editing_queue_idx = -1; t->send_on_idle = -1; }
void tui_queue_persist(TuiState *t) {
    if (!t || !t->s || t->s->no_session || !t->s->session_file[0]) return;
    Buf ev; buf_init(&ev); buf_puts(&ev, "{\"items\":[");
    for (size_t i = 0; i < t->n_queue; i++) { if (i) buf_push_c(&ev, ','); bs_jstr(&ev, t->queue[i]); }
    buf_puts(&ev, "]}"); session_append_event(t->s->session_file, ++t->s->seq, "session/queue", ev.data); buf_free(&ev);
}
static void restore_queue_from_json(TuiState *t, const Json *items) {
    queue_clear_mem(t);
    if (!items || items->kind != J_ARR) return;
    for (size_t i = 0; i < items->u.arr.len; i++) {
        const Json *it = items->u.arr.items[i];
        if (!it || it->kind != J_STR || bs_str_is_blank(it->u.str.s, it->u.str.len)) continue;
        char **nq = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *)); if (!nq) break;
        t->queue = nq; t->queue[t->n_queue++] = bs_strdup(it->u.str.s);
    }
}
int tui_load_entry_cb(const char *line, size_t len, void *ctx) {
    TuiState *t = (TuiState *)ctx; Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    if (ev && ev->kind == J_OBJ) {
        const char *tp = json_str(ev, "type", ""); const Json *d = json_get(ev, "data");
        if (!strcmp(tp, "user/message") && d) {
            const Json *src = json_get(d, "source"), *msg = json_get(d, "message"), *c = NULL;
            if (src) {
                const char *sk = json_str(src, "kind", "");
                if (!strcmp(sk, "subagent")) { Buf sb; buf_init(&sb); bs_sess_text_of_json(json_get(d, "content"), &sb); if (sb.len) tui_subagent_apply_loaded_result(t, json_str(src, "id", ""), sb.data, false); buf_free(&sb); arena_free(&a); return 0; }
                if (!strcmp(sk, "user")) { c = json_get(d, "content"); if (!c && msg) c = json_get(msg, "content"); }
            }
            else if (msg) { if (!strcmp(json_str(msg, "role", "user"), "user")) c = json_get(msg, "content"); }
            else if (!strcmp(json_str(d, "role", "user"), "user")) c = json_get(d, "content");
            Buf tb; buf_init(&tb); bs_sess_text_of_json(c, &tb);
            if (tb.len) { Entry *e = tui_push_entry(t, ENT_USER); tui_append_cell_safe(&e->text, tb.data, tb.len); }
            else if (c) { Entry *e = tui_push_entry(t, ENT_USER); buf_puts(&e->text, "[attached media]"); }
            buf_free(&tb);
        } else if (!strcmp(tp, "assistant/message") && d) {
            const Json *msg = json_get(d, "message"); const char *rc = msg ? json_str(msg, "reasoning_content", NULL) : NULL; if (!rc) rc = json_str(d, "reasoning_content", NULL);
            push_loaded_asst(t, msg ? json_get(msg, "content") : json_get(d, "content"), msg ? json_get(msg, "tool_calls") : json_get(d, "tool_calls"), rc);
        } else if (!strcmp(tp, "tool/result") && d) {
            const Json *msg = json_get(d, "message"), *src = msg ? msg : d;
            push_loaded_tool_result(t, json_str(src, "toolCallId", json_str(src, "tool_call_id", NULL)), json_get(src, "content"), json_bool(src, "isError", false));
        } else if (!strcmp(tp, "turn/end") && d) {
            const Json *rsn = json_get(d, "reason");
            if (strcmp(json_str(rsn, "kind", "completed"), "completed") != 0) {
                const char *emsg = json_str(rsn, "message", NULL), *ecode = json_str(rsn, "code", NULL); int64_t tn = json_i64(d, "turn", 0); char fb[256];
                if (emsg && *emsg) tui_add_notice(t, emsg, 2);
                else if (ecode && *ecode) { snprintf(fb, sizeof(fb), "Turn %lld error: %s", (long long)tn, ecode); tui_add_notice(t, fb, 2); }
                else if (tn > 0) { snprintf(fb, sizeof(fb), "Turn %lld ended with an error", (long long)tn); tui_add_notice(t, fb, 2); }
                else tui_add_notice(t, "Turn ended with an error", 2);
            }
        } else if (!strcmp(tp, "turn/error") && d) tui_add_notice(t, json_str(d, "message", json_str(d, "error", "Turn ended with an error")), 2);
        else if (!strcmp(tp, "session/queue") && d) restore_queue_from_json(t, json_get(d, "items"));
        else if (!*tp) {
            const char *role = json_str(ev, "role", ""); const Json *c = json_get(ev, "content");
            if (!strcmp(role, "user") && c) { Buf tb; buf_init(&tb); bs_sess_text_of_json(c, &tb); if (tb.len) { Entry *e = tui_push_entry(t, ENT_USER); tui_append_cell_safe(&e->text, tb.data, tb.len); } buf_free(&tb); }
            else if (!strcmp(role, "assistant")) push_loaded_asst(t, c, json_get(ev, "tool_calls"), json_str(ev, "reasoning_content", NULL));
            else if (!strcmp(role, "tool") && c) push_loaded_tool_result(t, json_str(ev, "toolCallId", json_str(ev, "tool_call_id", NULL)), c, json_bool(ev, "isError", false));
        }
    }
    arena_free(&a); return 0;
}
void tui_reset_fresh_session(TuiState *t, const char *notice) {
    AgentSession *s = t->s;
    if (t->busy || bs_agent_active_sub_count(s) > 0) { tui_set_toast(t, "active turn or subagents running (wait or Ctrl+C)"); return; }
    bs_agent_subpool_free(s); bs_agent_history_clear(s);
    s->seq = 0; s->total_in = 0; s->total_out = 0; s->total_cached = 0; s->turns = 0; s->total_decode_tok = 0; s->total_decode_s = 0; s->avg_tok_s = 0; s->total_ttft_ms = 0; s->avg_ttft_ms = 0; s->n_ttft = 0; s->resumed_interrupted = false; s->steps_since_todo = 0;
    memset(&s->last_stats, 0, sizeof(s->last_stats)); free(s->tctx.todos_json); s->tctx.todos_json = NULL;
    tui_entries_clear(t); queue_clear_mem(t); t->scroll_from_bottom = 0;
    if (!s->no_session) { gen_uuid_v4(s->session_id); session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model, mode_id_name(s->tctx.mode), "tui", NULL, 0, s->session_file, sizeof(s->session_file)); }
    if (notice) tui_add_notice(t, notice, 0);
}
void tui_resume_session_id(TuiState *t, const char *sid) {
    AgentSession *s = t->s; SessionMeta meta; char target_cwd[PATH_MAX];
    if (bs_agent_active_sub_count(s) > 0) { tui_set_toast(t, "background subagents running (wait or Ctrl+C)"); return; }
    snprintf(target_cwd, sizeof(target_cwd), "%s", s->tctx.cwd);
    if (session_find(sid, s->tctx.cwd, &meta) == 0 && meta.cwd[0]) { struct stat st; if (stat(meta.cwd, &st) == 0 && S_ISDIR(st.st_mode)) snprintf(target_cwd, sizeof(target_cwd), "%s", meta.cwd); }
    BsConfig cfg; config_load(&cfg, target_cwd, true);
    if (s->cfg.harness_explicit && s->cfg.harness) { free(cfg.harness); cfg.harness = bs_strdup(s->cfg.harness); cfg.harness_explicit = true; }
    if (s->cfg.lora_override && s->cfg.lora_override[0]) { free(cfg.lora_override); cfg.lora_override = bs_strdup(s->cfg.lora_override); }
    AgentSession tmp; int rc = agent_start(&tmp, &cfg, target_cwd, sid, false, false); config_free(&cfg);
    if (rc != 0) { tui_add_notice(t, "resume failed", 2); return; }
    char *ex = s->extra_rules ? bs_strdup(s->extra_rules) : NULL, *ac = s->allowed_tools_csv ? bs_strdup(s->allowed_tools_csv) : NULL, *dc = s->disallowed_tools_csv ? bs_strdup(s->disallowed_tools_csv) : NULL;
    bool dws = s->disable_web_search; agent_event_cb ev_cb = s->ev_cb; approval_fn app_cb = s->tctx.approve_cb; void *app_ctx = s->tctx.approve_ctx;
    agent_shutdown(s); *s = tmp; t->s = s; s->tctx.cfg = &s->cfg; s->tctx.session_file = s->session_file; s->tctx.sub_wake_ctx = s;
    s->extra_rules = ex; s->allowed_tools_csv = ac; s->disallowed_tools_csv = dc; s->disable_web_search = dws;
    s->ev_cb = ev_cb; s->tctx.approve_cb = app_cb; s->tctx.approve_ctx = app_ctx ? app_ctx : t; tui_bind_active_ev(t);
    tui_tildify_path(s->tctx.cwd, t->cwd_disp, sizeof(t->cwd_disp)); tui_refresh_git_branch(t);
    tui_entries_clear(t); queue_clear_mem(t);
    if (s->session_file[0]) session_stream_events(s->session_file, tui_load_entry_cb, t);
    t->scroll_from_bottom = 0; tui_add_notice(t, "resumed session", 0);
    if (t->s->resumed_interrupted) tui_add_notice(t, "Previous turn was interrupted; any prior background subagents stopped.", 1);
}

/* ---------- In-Process Multi-Chat Parking & Switching ---------- */
void tui_chat_first_prompt(const Entry *entries, size_t n_entries, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    for (size_t i = 0; i < n_entries; i++) {
        if (entries[i].kind != ENT_USER || !entries[i].text.data || !entries[i].text.len) continue;
        Buf tmp; buf_init(&tmp); const char *s = entries[i].text.data; size_t n = entries[i].text.len; bool sp = false;
        for (size_t j = 0; j < n; j++) { if (isspace((unsigned char)s[j])) { if (tmp.len > 0) sp = true; } else { if (sp) { buf_push_c(&tmp, ' '); sp = false; } buf_push_c(&tmp, s[j]); } }
        bool skip = !tmp.len || !strncmp(tmp.data, "<system-reminder>", 17) || !strncmp(tmp.data, "[Subagent", 9) || !strncmp(tmp.data, "[auto-recovery]", 15) || !strcmp(tmp.data, "Continue.");
        if (!skip) { bs_sess_utf8_copy_trunc(out, cap, tmp.data, 80); buf_free(&tmp); return; }
        buf_free(&tmp);
    }
    snprintf(out, cap, "(new chat)");
}
void tui_bind_active_ev(TuiState *t) {
    if (!t) return;
    if (!t->active_ev) t->active_ev = (TuiChatEvq *)calloc(1, sizeof(TuiChatEvq));
    if (!t->active_ev) return;
    t->active_ev->owner = t; t->active_ev->s = t->s; t->cancel_ptr = &t->active_ev->cancel_flag; t->bg_ptr = &t->active_ev->bg_flag;
    if (t->s) { t->s->ev_ctx = t->active_ev; if (t->s->tctx.approve_cb) t->s->tctx.approve_ctx = t->active_ev; t->s->tctx.cancel_flag = &t->active_ev->cancel_flag; t->s->tctx.bg_flag = &t->active_ev->bg_flag; }
}
static bool chat_is_empty_idle(const TuiState *t) { return !t->busy && t->n_queue == 0 && (!t->s || (bs_agent_active_sub_count(t->s) == 0 && t->s->turns == 0)) && t->n_entries == 0; }
static bool bg_is_empty_idle(const TuiBgChat *bg) { return !bg->busy && bg->n_queue == 0 && (!bg->s || (bs_agent_active_sub_count(bg->s) == 0 && bg->s->turns == 0)) && bg->n_entries == 0; }
static void free_evq_items(UiEv *q, size_t n) { for (size_t i = 0; i < n; i++) { free(q[i].kind); free(q[i].text); free(q[i].tool); } free(q); }
static void free_bg_chat(TuiBgChat *bg) {
    if (!bg) return;
    for (size_t i = 0; i < bg->n_entries; i++) { buf_free(&bg->entries[i].text); md_lines_free(&bg->entries[i].cached_md); }
    free(bg->entries); for (size_t i = 0; i < bg->n_subagents; i++) buf_free(&bg->subagents[i].log);
    free(bg->subagents); str_list_free(bg->queue, bg->n_queue);
    if (bg->s) {
        if (bg->owns_session) { agent_shutdown(bg->s); free(bg->s); }
        else { bs_agent_subpool_free(bg->s); bg->s->ev_cb = NULL; bg->s->ev_ctx = NULL; bg->s->tctx.approve_cb = NULL; bg->s->tctx.approve_ctx = NULL; bg->s->tctx.cancel_flag = NULL; bg->s->tctx.bg_flag = NULL; }
    }
    if (bg->ev) { free_evq_items(bg->ev->evq, bg->ev->n_evq); free(bg->ev); }
    free(bg);
}

#define SWP(T, a, b) do { T _tmp = (a); (a) = (b); (b) = _tmp; } while (0)
static void swap_active_with_bg(TuiState *t, TuiBgChat *bg) {
    SWP(AgentSession *, t->s, bg->s); SWP(TuiChatEvq *, t->active_ev, bg->ev); SWP(bool, t->owns_active_session, bg->owns_session);
    SWP(Entry *, t->entries, bg->entries); SWP(size_t, t->n_entries, bg->n_entries); SWP(size_t, t->cap_entries, bg->cap_entries);
    SWP(SubagentView *, t->subagents, bg->subagents); SWP(size_t, t->n_subagents, bg->n_subagents); SWP(size_t, t->cap_subagents, bg->cap_subagents);
    SWP(char **, t->queue, bg->queue); SWP(size_t, t->n_queue, bg->n_queue);
    SWP(pthread_t, t->worker, bg->worker); SWP(bool, t->worker_active, bg->worker_active); SWP(bool, t->busy, bg->busy);
    SWP(uint64_t, t->turn_start_ms, bg->turn_start_ms); SWP(size_t, t->scroll_from_bottom, bg->scroll_from_bottom);
    SWP(int64_t, t->send_on_idle, bg->send_on_idle); SWP(int64_t, t->editing_queue_idx, bg->editing_queue_idx);
    tui_chat_first_prompt(bg->entries, bg->n_entries, bg->title, sizeof(bg->title));
    if (t->active_ev) { t->cancel_ptr = &t->active_ev->cancel_flag; t->bg_ptr = &t->active_ev->bg_flag; } else { t->cancel_ptr = &t->cancel_local; t->bg_ptr = &t->bg_local; }
    t->sel_entry = -1; t->focus = 0; t->active_subagent = -1; t->csel_active = false; t->drag_kind = 0;
    if (t->modal.type == MODAL_SUBAGENT) tui_modal_clear(&t->modal);
}
#undef SWP
static bool park_active_chat_locked(TuiState *t) {
    tui_bind_active_ev(t);
    TuiBgChat *bg = (TuiBgChat *)calloc(1, sizeof(*bg)); if (!bg) return false;
    bg->send_on_idle = -1; bg->editing_queue_idx = -1;
    if (t->n_bg_chats == t->cap_bg_chats) {
        size_t nc = t->cap_bg_chats ? t->cap_bg_chats * 2 : 4;
        TuiBgChat **nb = (TuiBgChat **)realloc(t->bg_chats, nc * sizeof(*nb)); if (!nb) { free(bg); return false; }
        t->bg_chats = nb; t->cap_bg_chats = nc;
    }
    swap_active_with_bg(t, bg);
    t->bg_chats[t->n_bg_chats++] = bg;
    return true;
}
bool tui_park_and_new_session(TuiState *t, const char *notice) {
    if (!t || !t->s) return false;
    if (chat_is_empty_idle(t)) { tui_reset_fresh_session(t, notice); return true; }
    AgentSession *old = t->s;
    char cwd[PATH_MAX]; snprintf(cwd, sizeof(cwd), "%s", old->tctx.cwd);
    bool nos = old->no_session, dws = old->disable_web_search;
    char *ex = old->extra_rules ? bs_strdup(old->extra_rules) : NULL, *ac = old->allowed_tools_csv ? bs_strdup(old->allowed_tools_csv) : NULL, *dc = old->disallowed_tools_csv ? bs_strdup(old->disallowed_tools_csv) : NULL;
    agent_event_cb evcb = old->ev_cb; approval_fn apcb = old->tctx.approve_cb;
    AgentSession *ns = (AgentSession *)calloc(1, sizeof(*ns));
    if (!ns || agent_start(ns, &old->cfg, cwd, NULL, false, nos) != 0) { free(ns); free(ex); free(ac); free(dc); tui_add_notice(t, "failed to create new session", 2); return false; }
    snprintf(ns->provider, sizeof(ns->provider), "%s", old->provider); snprintf(ns->model, sizeof(ns->model), "%s", old->model);
    snprintf(ns->effort, sizeof(ns->effort), "%s", old->effort); snprintf(ns->variant, sizeof(ns->variant), "%s", old->variant);
    snprintf(ns->harness, sizeof(ns->harness), "%s", old->harness);
    snprintf(ns->lora_override, sizeof(ns->lora_override), "%s", old->lora_override); ns->tctx.mode = old->tctx.mode; bs_harness_cache_ui(ns); agent_refresh_route(ns);
    if (!park_active_chat_locked(t)) { agent_shutdown(ns); free(ns); free(ex); free(ac); free(dc); tui_add_notice(t, "failed to park active session", 2); return false; }
    ns->ev_cb = evcb; ns->tctx.approve_cb = apcb;
    ns->extra_rules = ex; ns->allowed_tools_csv = ac; ns->disallowed_tools_csv = dc; ns->disable_web_search = dws;
    t->s = ns; t->owns_active_session = true; tui_bind_active_ev(t);
    if (notice) tui_add_notice(t, notice, 0);
    return true;
}
bool tui_switch_bg_chat(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_bg_chats) return false;
    tui_bind_active_ev(t); TuiBgChat *bg = t->bg_chats[idx]; swap_active_with_bg(t, bg);
    if (bg_is_empty_idle(bg) && bg->owns_session) {
        free_bg_chat(bg);
        if (idx + 1 < t->n_bg_chats) memmove(&t->bg_chats[idx], &t->bg_chats[idx + 1], (t->n_bg_chats - idx - 1) * sizeof(*t->bg_chats));
        t->n_bg_chats--;
    }
    if (t->s) { tui_tildify_path(t->s->tctx.cwd, t->cwd_disp, sizeof(t->cwd_disp)); tui_refresh_git_branch(t); }
    return true;
}
void tui_park_and_resume_session(TuiState *t, const char *sid) {
    if (!t || !sid || !*sid || !t->s || !strcmp(t->s->session_id, sid)) return;
    for (size_t i = 0; i < t->n_bg_chats; i++) if (t->bg_chats[i] && t->bg_chats[i]->s && !strcmp(t->bg_chats[i]->s->session_id, sid)) { tui_switch_bg_chat(t, i); return; }
    if (!chat_is_empty_idle(t) && !tui_park_and_new_session(t, NULL)) return;
    tui_resume_session_id(t, sid);
}
size_t tui_bg_busy_count(const TuiState *t) {
    size_t n = 0;
    for (size_t i = 0; t && i < t->n_bg_chats; i++) if (t->bg_chats[i] && (t->bg_chats[i]->busy || (t->bg_chats[i]->s && bs_agent_active_sub_count(t->bg_chats[i]->s) > 0))) n++;
    return n;
}
void tui_bg_chats_shutdown(TuiState *t) {
    if (!t) return;
    for (size_t i = 0; i < t->n_bg_chats; i++) { TuiBgChat *bg = t->bg_chats[i]; if (!bg) continue; if (bg->ev) __atomic_store_n(&bg->ev->cancel_flag, 1, __ATOMIC_RELEASE); if (bg->s) bs_agent_cancel_all_subs(bg->s); }
    if (t->active_ev) __atomic_store_n(&t->active_ev->cancel_flag, 1, __ATOMIC_RELEASE);
    if (t->s) bs_agent_cancel_all_subs(t->s);
    pthread_mutex_lock(&t->mu); t->app_dec = APPROVE_DENY; t->app_resolved = true; pthread_cond_broadcast(&t->app_cv); pthread_mutex_unlock(&t->mu);
    for (size_t i = 0; i < t->n_bg_chats; i++) { TuiBgChat *bg = t->bg_chats[i]; if (!bg) continue; if (bg->worker_active) { pthread_join(bg->worker, NULL); bg->worker_active = false; } free_bg_chat(bg); }
    free(t->bg_chats); t->bg_chats = NULL; t->n_bg_chats = t->cap_bg_chats = 0;
    if (t->worker_active) { pthread_join(t->worker, NULL); t->worker_active = false; }
    if (t->s) {
        if (t->owns_active_session) { agent_shutdown(t->s); free(t->s); t->s = NULL; t->owns_active_session = false; }
        else { bs_agent_subpool_free(t->s); t->s->ev_cb = NULL; t->s->ev_ctx = NULL; t->s->tctx.approve_cb = NULL; t->s->tctx.approve_ctx = NULL; t->s->tctx.cancel_flag = NULL; t->s->tctx.bg_flag = NULL; }
    }
    if (t->active_ev) { free_evq_items(t->active_ev->evq, t->active_ev->n_evq); free(t->active_ev); t->active_ev = NULL; }
}
bool tui_start_new_chat_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs) {
    if (!t) { for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]); free(imgs); return false; }
    if (!tui_park_and_new_session(t, NULL)) { for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]); free(imgs); return false; }
    return tui_start_turn(t, text, imgs, n_imgs);
}
void tui_begin_edit_queued(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return;
    if (t->editing_queue_idx >= 0 && t->prompt.len > 0) { size_t prev = (size_t)t->editing_queue_idx; t->editing_queue_idx = -1; if (prev > t->n_queue) prev = t->n_queue; tui_queue_insert(t, prev, t->prompt.data); if (prev <= idx) idx++; }
    char *txt = tui_queue_take(t, idx); buf_clear(&t->prompt); if (txt) { buf_puts(&t->prompt, txt); free(txt); }
    t->cursor = t->prompt.len; t->prompt_scroll = 0; t->desired_col = -1; t->hist_idx = -1; t->psel_anchor = -1;
    t->editing_queue_idx = (int64_t)idx; t->focus = 0; tui_rebuild_dropdown(t); tui_set_toast(t, "editing queued prompt (Enter re-queues in place)");
}
void tui_send_queued_now(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return;
    if (t->busy) { t->send_on_idle = (int64_t)idx; if (t->bg_ptr) __atomic_store_n(t->bg_ptr, 1, __ATOMIC_RELEASE); tui_cancel_turn(t); tui_set_toast(t, "backgrounding running work & sending queued prompt"); return; }
    tui_queue_start_idx(t, idx);
}
void tui_cancel_queued(TuiState *t, size_t idx) { if (t && idx < t->n_queue) { tui_queue_remove(t, idx); tui_set_toast(t, "cancelled queued prompt"); } }
void tui_handle_paste(TuiState *t, const char *data, size_t len) {
    if (!data || !len) return;
    Buf norm; buf_init(&norm);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)data[i];
        if (c == '\r') { if (i + 1 < len && data[i + 1] == '\n') i++; buf_push_c(&norm, '\n'); }
        else if (c == '\t') buf_puts(&norm, "  ");
        else if (c == '\n' || (c >= 0x20 && c != 0x7f)) buf_push_c(&norm, (char)c);
    }
    if (!norm.len) { buf_free(&norm); return; }
    bool dash_p = (t->modal.type == MODAL_PICKER && t->modal.dashboard && !t->modal.filter_focus);
    if (t->modal.type == MODAL_APPROVAL) {
        t->modal.app_hot_ch = 0; t->modal.app_confirm_always = false; t->modal.app_typed = true; t->psel_anchor = -1;
        snprintf(t->modal.app_note, sizeof(t->modal.app_note), "pasted text goes to the input box"); tui_prompt_ins(&t->prompt, &t->cursor, norm.data, norm.len); t->desired_col = -1;
    } else if (t->modal.type == MODAL_INPUT || (t->modal.type == MODAL_PICKER && t->modal.searchable && !dash_p)) {
        for (size_t i = 0; i < norm.len; i++) if (norm.data[i] != '\n') buf_push_c(&t->modal.input, norm.data[i]);
        if (t->modal.type == MODAL_PICKER) t->modal.pick_idx = 0;
    } else if (t->modal.type == MODAL_NONE || dash_p) {
        t->focus = 0;
        if (!tui_try_attach_image_paths(t, norm.data, norm.len)) {
            size_t lo = 0, hi = 0; if (tui_psel_bounds(t, &lo, &hi)) tui_prompt_del(&t->prompt, lo, hi, &t->cursor);
            t->psel_anchor = -1; t->csel_active = false; tui_prompt_ins(&t->prompt, &t->cursor, norm.data, norm.len); tui_rebuild_dropdown(t); t->desired_col = -1;
        }
    }
    buf_free(&norm);
}
