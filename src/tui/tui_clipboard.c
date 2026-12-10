#include "tui_internal.h"

bool tui_is_img_ext_n(const char *p, size_t n) {
    if (!p) return false;
    static const char *const ex[] = {".png",".jpg",".jpeg",".webp",".gif",".pdf"};
    for (size_t i = 0; i < 6; i++) {
        size_t el = strlen(ex[i]);
        if (n >= el && strncasecmp(p + n - el, ex[i], el) == 0) return true;
    }
    return false;
}

bool tui_is_img_ext(const char *p) { return p && tui_is_img_ext_n(p, strlen(p)); }

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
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
        single_q = (raw[0] == '\'');
        raw++; raw_len -= 2;
    }
    Buf u; buf_init(&u);
    for (size_t i = 0; i < raw_len; ) {
        if (!single_q && raw[i] == '\\' && i + 1 < raw_len) { buf_push_c(&u, raw[i + 1]); i += 2; }
        else buf_push_c(&u, raw[i++]);
    }
    const char *s = u.data ? u.data : "";
    size_t sl = u.len;
    bool is_uri = false;
    if (sl >= 17 && !strncasecmp(s, "file://localhost/", 17)) { s += 16; sl -= 16; is_uri = true; }
    else if (sl >= 8 && !strncasecmp(s, "file:///", 8)) { s += 7; sl -= 7; is_uri = true; }
    Buf dec; buf_init(&dec);
    if (is_uri) {
        for (size_t i = 0; i < sl; ) {
            if (s[i] == '%' && i + 2 < sl && hex_val(s[i + 1]) >= 0 && hex_val(s[i + 2]) >= 0) {
                buf_push_c(&dec, (char)((hex_val(s[i + 1]) << 4) | hex_val(s[i + 2])));
                i += 3;
            } else buf_push_c(&dec, s[i++]);
        }
        s = dec.data ? dec.data : "";
        sl = dec.len;
    }
    if (sl >= 2 && s[0] == '~' && s[1] == '/') {
        const char *home = getenv("HOME");
        tui_join_cwd(out, cap, home ? home : "", s + 2);
    } else if (sl == 1 && s[0] == '~') {
        const char *home = getenv("HOME");
        snprintf(out, cap, "%s", home ? home : "");
    } else {
        tui_join_cwd(out, cap, cwd, s);
    }
    buf_free(&dec);
    buf_free(&u);
}

static size_t scan_shell_token(const char *s, size_t len, size_t start) {
    size_t j = start;
    char q = 0;
    while (j < len) {
        char c = s[j];
        if (q) {
            if (q == '"' && c == '\\' && j + 1 < len) { j += 2; continue; }
            if (c == q) q = 0;
            j++;
        } else {
            if (c == '\\' && j + 1 < len) { j += 2; continue; }
            if (c == '\'' || c == '"') { q = c; j++; continue; }
            if (isspace((unsigned char)c)) break;
            j++;
        }
    }
    return j;
}

static bool attach_loaded_image(TuiState *t, const ImageAttachment *att) {
    ImageAttachment *np = (ImageAttachment *)realloc(t->pending_imgs, (t->n_pending_imgs + 1) * sizeof(ImageAttachment));
    if (!np) return false;
    t->pending_imgs = np;
    t->pending_imgs[t->n_pending_imgs++] = *att;
    return true;
}

bool tui_try_attach_image_paths(TuiState *t, const char *text, size_t len) {
    if (!text || !len) return false;
    char **paths = NULL;
    size_t np = 0, cap = 0, i = 0;
    while (i < len) {
        while (i < len && isspace((unsigned char)text[i])) i++;
        if (i >= len) break;
        size_t j = scan_shell_token(text, len, i);
        const char *tok = text + i;
        size_t tlen = j - i;
        if (tlen > 1 && tok[0] == '@') { tok++; tlen--; }
        char full[PATH_MAX];
        tui_clean_path_token(tok, tlen, t->s->tctx.cwd, full, sizeof(full));
        struct stat st;
        if (!tui_is_img_ext(full) || stat(full, &st) != 0 || !S_ISREG(st.st_mode)) {
            str_list_free(paths, np);
            return false;
        }
        if (np == cap) { cap = cap ? cap * 2 : 4; paths = (char **)realloc(paths, cap * sizeof(char *)); }
        paths[np++] = bs_strdup(full);
        i = j;
    }
    if (np == 0) { free(paths); return false; }
    size_t added = 0;
    char last_err[128] = "";
    for (size_t k = 0; k < np; k++) {
        ImageAttachment att;
        char err[128] = "";
        if (load_image_attachment(paths[k], &att, err, sizeof(err)) == 0) {
            if (attach_loaded_image(t, &att)) added++;
            else image_attachment_free(&att);
        } else if (err[0]) {
            snprintf(last_err, sizeof(last_err), "%s", err);
        }
    }
    str_list_free(paths, np);
    if (added > 0) {
        size_t n_img = 0, n_pdf = 0;
        char noun[64], msg[80];
        tui_count_attach_kinds(t->pending_imgs + t->n_pending_imgs - added, added, &n_img, &n_pdf);
        tui_format_attach_noun(n_img, n_pdf, false, noun, sizeof(noun));
        snprintf(msg, sizeof(msg), "attached %s", noun);
        tui_add_notice(t, msg, 0);
        return true;
    }
    if (last_err[0]) tui_add_notice(t, last_err, 1);
    return false;
}

void tui_extract_prompt_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n) {
    buf_clear(out_txt);
    size_t len = in ? strlen(in) : 0;
    for (size_t i = 0; i < len; ) {
        if (isspace((unsigned char)in[i])) {
            buf_push_c(out_txt, in[i++]);
            continue;
        }
        size_t j = scan_shell_token(in, len, i);
        const char *tok = in + i;
        size_t tlen = j - i;
        bool had_at = (tlen > 1 && tok[0] == '@');
        if (had_at) { tok++; tlen--; }
        bool looks_path = had_at || tok[0] == '/' || tok[0] == '~' || tok[0] == '\'' || tok[0] == '"' ||
                          (tlen >= 2 && tok[0] == '.' && tok[1] == '/') ||
                          (tlen >= 3 && tok[0] == '.' && tok[1] == '.' && tok[2] == '/') ||
                          (tlen >= 7 && !strncasecmp(tok, "file://", 7));
        if (looks_path || tui_is_img_ext_n(tok, tlen)) {
            char full[PATH_MAX];
            tui_clean_path_token(tok, tlen, t->s->tctx.cwd, full, sizeof(full));
            struct stat st;
            ImageAttachment att;
            char err[128];
            if (tui_is_img_ext(full) && stat(full, &st) == 0 && S_ISREG(st.st_mode) &&
                load_image_attachment(full, &att, err, sizeof(err)) == 0) {
                *out_imgs = (ImageAttachment *)realloc(*out_imgs, (*out_n + 1) * sizeof(ImageAttachment));
                (*out_imgs)[(*out_n)++] = att;
                i = j;
                while (i < len && (in[i] == ' ' || in[i] == '\t')) i++;
                continue;
            }
        }
        buf_push(out_txt, in + i, j - i);
        i = j;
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
    if (pid < 0) {
        if (out_buf) { close(pfd[0]); close(pfd[1]); }
        return -1;
    }
    if (pid == 0) {
        int dn = open("/dev/null", O_RDWR);
        if (dn >= 0) {
            if (dn != STDIN_FILENO) dup2(dn, STDIN_FILENO);
            if (dn != STDERR_FILENO) dup2(dn, STDERR_FILENO);
            if (!out_path && !out_buf && dn != STDOUT_FILENO) dup2(dn, STDOUT_FILENO);
            if (dn != STDIN_FILENO && dn != STDOUT_FILENO && dn != STDERR_FILENO) close(dn);
        }
        if (out_buf) {
            close(pfd[0]);
            if (pfd[1] != STDOUT_FILENO) { dup2(pfd[1], STDOUT_FILENO); close(pfd[1]); }
        } else if (out_path) {
            int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (fd < 0) _exit(127);
            if (fd != STDOUT_FILENO) { dup2(fd, STDOUT_FILENO); close(fd); }
        }
        execvp(argv[0], argv);
        _exit(127);
    }

    uint64_t deadline = now_ms() + (uint64_t)timeout_ms;
    bool timed_out = false;
    if (out_buf) {
        close(pfd[1]);
        int fl = fcntl(pfd[0], F_GETFL, 0);
        if (fl >= 0) fcntl(pfd[0], F_SETFL, fl | O_NONBLOCK);
        for (;;) {
            uint64_t now = now_ms();
            if (now >= deadline) { timed_out = true; break; }
            struct pollfd pf = { .fd = pfd[0], .events = POLLIN };
            int pr = poll(&pf, 1, (int)(deadline - now));
            if (pr < 0) { if (errno == EINTR) continue; break; }
            if (pr == 0) { timed_out = true; break; }
            char tmp[4096];
            ssize_t r = read(pfd[0], tmp, sizeof(tmp));
            if (r > 0) {
                if (out_buf->len + (size_t)r > 4 * 1024 * 1024) { timed_out = true; break; }
                buf_push(out_buf, tmp, (size_t)r);
            } else if (r == 0) {
                break;
            } else if (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK) {
                break;
            }
        }
        close(pfd[0]);
    }

    int st = -1;
    for (;;) {
        if (timed_out) {
            kill(pid, SIGKILL);
            while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
            return -1;
        }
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
    buf_free(&txt);
    return ok;
}

void tui_attach_clipboard_or_text(TuiState *t) {
    char tmp[128];
    snprintf(tmp, sizeof(tmp), "/tmp/bscode-clip-%d-%llu.img", (int)getpid(), (unsigned long long)now_ms());
    unlink(tmp);
#ifdef __APPLE__
    char script[512];
    snprintf(script, sizeof(script),
             "try\n"
             "set d to the clipboard as \xc2\xab" "class PNGf\xc2\xbb\n"
             "set f to open for access POSIX file \"%s\" with write permission\n"
             "write d to f\n"
             "close access f\n"
             "on error\n"
             "try\n"
             "set d to the clipboard as \xc2\xab" "class JPEG\xc2\xbb\n"
             "set f to open for access POSIX file \"%s\" with write permission\n"
             "write d to f\n"
             "close access f\n"
             "on error\n"
             "error \"no_img\"\n"
             "end try\n"
             "end try", tmp, tmp);
    char *osa_argv[] = {"osascript", "-e", script, NULL};
    struct stat fst;
    if (run_clip_proc(osa_argv, NULL, NULL, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
        ImageAttachment att; char err[128] = "";
        int lrc = load_image_attachment(tmp, &att, err, sizeof(err));
        unlink(tmp);
        if (lrc == 0 && attach_loaded_image(t, &att)) tui_add_notice(t, "attached image", 0);
        else { if (lrc == 0) image_attachment_free(&att); tui_add_notice(t, err[0] ? err : "image load failed", 1); }
        return;
    }
    unlink(tmp);
    char *pb_argv[] = {"pbpaste", NULL};
    if (try_paste_text_cmd(t, pb_argv)) return;
    tui_add_notice(t, "clipboard empty", 1);
#else
    char *const img_cmds[][8] = {
        {"wl-paste", "--type", "image/png", NULL},
        {"wl-paste", "--type", "image/jpeg", NULL},
        {"wl-paste", "--type", "image/webp", NULL},
        {"wl-paste", "--type", "image/gif", NULL},
        {"xclip", "-selection", "clipboard", "-t", "image/png", "-o", NULL},
        {"xclip", "-selection", "clipboard", "-t", "image/jpeg", "-o", NULL},
    };
    for (size_t i = 0; i < sizeof(img_cmds) / sizeof(img_cmds[0]); i++) {
        unlink(tmp);
        struct stat fst;
        if (run_clip_proc(img_cmds[i], tmp, NULL, 2000) == 0 && stat(tmp, &fst) == 0 && fst.st_size > 0) {
            ImageAttachment att; char err[128] = "";
            int lrc = load_image_attachment(tmp, &att, err, sizeof(err));
            if (lrc == 0 && attach_loaded_image(t, &att)) {
                unlink(tmp);
                tui_add_notice(t, "attached image", 0);
                return;
            }
            if (lrc == 0) image_attachment_free(&att);
        }
        unlink(tmp);
    }
    char *wl_txt[] = {"wl-paste", "--no-newline", NULL};
    char *xc_txt[] = {"xclip", "-selection", "clipboard", "-o", NULL};
    if (try_paste_text_cmd(t, wl_txt) || try_paste_text_cmd(t, xc_txt)) return;
    tui_add_notice(t, "clipboard empty", 1);
#endif
}
