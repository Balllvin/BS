#include "bs_agent.h"

static int g_win_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_sig_quit = 0;

static void on_winch(int s) {
    (void)s;
    if (g_win_pipe[1] >= 0) {
        char b = 'W';
        ssize_t r = write(g_win_pipe[1], &b, 1);
        (void)r;
    }
}

static void on_term_sig(int s) {
    (void)s;
    g_sig_quit = 1;
}

static void set_nb(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void term_enter(TuiState *t) {
    if (tcgetattr(STDIN_FILENO, &t->orig_tio) == 0) {
        t->tio_saved = true;
        struct termios raw = t->orig_tio;
        raw.c_iflag &= (tcflag_t)~(ICRNL | IXON | INLCR | IGNCR);
        raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | ISIG | IEXTEN);
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }
    Buf b; buf_init(&b);
    if (t->alt_screen) buf_puts(&b, "\x1b[?1049h");
    buf_puts(&b, "\x1b[?25l\x1b[?2004h");
    if (t->mouse_on) buf_puts(&b, "\x1b[?1000h\x1b[?1006h");
    tui_write_all(STDOUT_FILENO, b.data, b.len);
    buf_free(&b);
}

static void term_leave(TuiState *t) {
    Buf b; buf_init(&b);
    if (t->mouse_on) buf_puts(&b, "\x1b[?1006l\x1b[?1000l");
    buf_puts(&b, "\x1b[?2004l\x1b[?25h\x1b[0m");
    if (t->alt_screen) buf_puts(&b, "\x1b[?1049l");
    tui_write_all(STDOUT_FILENO, b.data, b.len);
    buf_free(&b);
    if (t->tio_saved) tcsetattr(STDIN_FILENO, TCSAFLUSH, &t->orig_tio);
}

static void update_winsz(TuiState *t) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
        t->cols = ws.ws_col;
        t->rows = ws.ws_row;
    } else {
        t->cols = 80;
        t->rows = 24;
    }
    if (t->cols < 20) t->cols = 20;
    if (t->rows < 10) t->rows = 10;
}

static void push_uiev(TuiState *t, const UiEv *src, char sb) {
    pthread_mutex_lock(&t->mu);
    if (t->n_evq == t->cap_evq) {
        t->cap_evq = t->cap_evq ? t->cap_evq * 2 : 32;
        t->evq = (UiEv *)realloc(t->evq, t->cap_evq * sizeof(UiEv));
    }
    t->evq[t->n_evq++] = *src;
    pthread_mutex_unlock(&t->mu);
    ssize_t w = write(t->ev_pipe[1], &sb, 1);
    (void)w;
}

static void tui_ev_cb(const AgentUiEvent *ev, void *ctx) {
    if (!ev || !ev->kind) return;
    UiEv q = {0};
    q.kind = bs_strdup(ev->kind);
    q.text = ev->text ? bs_strdup(ev->text) : NULL;
    q.tool = ev->tool ? bs_strdup(ev->tool) : NULL;
    q.ok = ev->ok;
    if (ev->stats) { q.stats = *ev->stats; q.has_stats = true; }
    push_uiev((TuiState *)ctx, &q, 'E');
}

static ApprovalDecision tui_approve_cb(const ApprovalRequest *req, void *ctx) {
    TuiState *t = (TuiState *)ctx;
    pthread_mutex_lock(&t->mu);
    snprintf(t->app_req_tool, sizeof(t->app_req_tool), "%s", req && req->tool ? req->tool : "tool");
    snprintf(t->app_req_sum, sizeof(t->app_req_sum), "%s", req && req->summary ? req->summary : "");
    snprintf(t->app_req_det, sizeof(t->app_req_det), "%s", req && req->detail ? req->detail : "");
    t->app_req = (ApprovalRequest){
        t->app_req_tool, t->app_req_sum, t->app_req_det,
        req ? req->is_network : false, req ? req->is_escalation : false
    };
    t->app_resolved = false;
    t->app_waiting = true;
    char b = 'A';
    ssize_t w = write(t->ev_pipe[1], &b, 1);
    (void)w;
    while (!t->app_resolved && !(*t->cancel_ptr)) pthread_cond_wait(&t->app_cv, &t->mu);
    ApprovalDecision d = t->app_resolved ? t->app_dec : APPROVE_DENY;
    t->app_waiting = false;
    pthread_mutex_unlock(&t->mu);
    return d;
}

typedef struct { TuiState *t; char *prompt; ImageAttachment *imgs; size_t n_imgs; } TurnArgs;

static void *turn_worker(void *arg) {
    TurnArgs *ta = (TurnArgs *)arg;
    TuiState *t = ta->t;
    Buf out; buf_init(&out);
    LlmErrorCode code = LLM_OK;
    int rc = agent_run_turn(t->s, ta->prompt, ta->imgs, ta->n_imgs, &out, &code);
    buf_free(&out);
    free(ta->prompt);
    for (size_t i = 0; i < ta->n_imgs; i++) image_attachment_free(&ta->imgs[i]);
    free(ta->imgs);
    free(ta);
    UiEv q = {0};
    q.is_done = true;
    q.rc = rc;
    q.code = code;
    if (t->s->last_stats.has_stats) { q.stats = t->s->last_stats; q.has_stats = true; }
    push_uiev(t, &q, 'D');
    return NULL;
}

void tui_start_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs) {
    if (t->busy) return;
    const char *prompt_txt = text ? text : "";
    *t->cancel_ptr = 0;
    if (t->bg_ptr) *t->bg_ptr = 0;
    t->s->ev_cb = tui_ev_cb; t->s->ev_ctx = t;
    t->s->tctx.approve_cb = tui_approve_cb; t->s->tctx.approve_ctx = t;
    t->s->tctx.cancel_flag = t->cancel_ptr;
    t->s->tctx.bg_flag = t->bg_ptr;

    Entry *ue = tui_push_entry(t, ENT_USER);
    if (n_imgs > 0) {
        size_t ni = 0, np = 0; char abuf[64];
        tui_count_attach_kinds(imgs, n_imgs, &ni, &np);
        tui_format_attach_noun(ni, np, true, abuf, sizeof(abuf));
        if (*prompt_txt) {
            tui_append_cell_safe(&ue->text, prompt_txt, strlen(prompt_txt));
            buf_printf(&ue->text, "  [%s]", abuf);
        } else {
            buf_printf(&ue->text, "[%s]", abuf);
        }
    } else if (*prompt_txt) {
        tui_append_cell_safe(&ue->text, prompt_txt, strlen(prompt_txt));
    }

    t->scroll_from_bottom = 0;
    t->busy = true;
    t->turn_start_ms = now_ms();
    TurnArgs *ta = (TurnArgs *)calloc(1, sizeof(*ta));
    ta->t = t; ta->prompt = bs_strdup(prompt_txt); ta->imgs = imgs; ta->n_imgs = n_imgs;
    pthread_attr_t attr;
    bool has_attr = (pthread_attr_init(&attr) == 0);
    if (has_attr) pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    int prc = pthread_create(&t->worker, has_attr ? &attr : NULL, turn_worker, ta);
    if (has_attr) pthread_attr_destroy(&attr);
    if (prc == 0) {
        t->worker_active = true;
    } else {
        t->busy = false;
        free(ta->prompt);
        for (size_t i = 0; i < ta->n_imgs; i++) image_attachment_free(&ta->imgs[i]);
        free(ta->imgs);
        free(ta);
        tui_add_notice(t, "failed to start turn thread", 2);
    }
}

void tui_apply_approval(TuiState *t, ApprovalDecision dec) {
    pthread_mutex_lock(&t->mu);
    t->app_dec = dec;
    t->app_resolved = true;
    pthread_cond_signal(&t->app_cv);
    pthread_mutex_unlock(&t->mu);
    if (t->modal.type == MODAL_APPROVAL) tui_modal_clear(&t->modal);
}

static void drain_worker_events(TuiState *t, bool *out_urgent, bool *out_stream) {
    char drain[128];
    while (read(t->ev_pipe[0], drain, sizeof(drain)) > 0) {}
    UiEv *local = NULL; size_t n = 0; bool open_app = false, urgent = false, stream = false;
    ApprovalRequest rc_app = {0}; char rt[64], rs[256], rd[1024];

    pthread_mutex_lock(&t->mu);
    if (t->n_evq > 0) { local = t->evq; n = t->n_evq; t->evq = NULL; t->n_evq = t->cap_evq = 0; }
    if (t->app_waiting && !t->app_resolved && t->modal.type != MODAL_APPROVAL) {
        open_app = true;
        snprintf(rt, sizeof(rt), "%s", t->app_req_tool);
        snprintf(rs, sizeof(rs), "%s", t->app_req_sum);
        snprintf(rd, sizeof(rd), "%s", t->app_req_det);
        rc_app = t->app_req;
    }
    pthread_mutex_unlock(&t->mu);

    for (size_t i = 0; i < n; i++) {
        UiEv *ev = &local[i];
        if (ev->has_stats) { t->s->last_stats = ev->stats; urgent = true; }
        if (ev->is_done) {
            urgent = true;
            if (t->worker_active) { pthread_join(t->worker, NULL); t->worker_active = false; }
            t->busy = false;
            tui_subagent_finish_active(t);
            if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            if (t->s->tctx.todos_json && *t->s->tctx.todos_json) {
                Entry *pe = tui_push_entry(t, ENT_PLAN);
                buf_puts(&pe->text, t->s->tctx.todos_json);
            }
            if (ev->rc != 0 && ev->code != LLM_OK && ev->code != LLM_INTERRUPTED) {
                tui_add_notice(t, "Turn stopped after recovery retries exhausted", 2);
            }
            if (t->n_queue > 0) {
                if (ev->rc == 0 && ev->code == LLM_OK && !*t->cancel_ptr) {
                    char *nxt = t->queue[0];
                    memmove(&t->queue[0], &t->queue[1], --t->n_queue * sizeof(char *));
                    if (t->n_queue == 0) { free(t->queue); t->queue = NULL; }
                    if (t->editing_queue_idx > 0) t->editing_queue_idx--;
                    tui_queue_persist(t);
                    tui_start_turn(t, nxt, NULL, 0);
                    free(nxt);
                } else if (ev->rc != 0 || ev->code != LLM_OK) {
                    tui_queue_persist(t);
                    tui_add_notice(t, "Turn stopped on error \xe2\x80\x94 queued prompts paused (/queue send to resume)", 1);
                }
            }
            continue;
        }
        if (tui_subagent_handle_event(t, ev)) {
            if (!strcmp(ev->kind, "subagent_delta") || !strcmp(ev->kind, "subagent_thinking")) stream = true;
            else urgent = true;
            continue;
        }
        if ((!strcmp(ev->kind, "delta") || !strcmp(ev->kind, "thinking")) && ev->text) {
            EntryKind ek = !strcmp(ev->kind, "delta") ? ENT_ASST : ENT_THOUGHT;
            Entry *last = t->n_entries ? &t->entries[t->n_entries - 1] : NULL;
            if (!last || last->kind != ek) { last = tui_push_entry(t, ek); last->open = true; }
            tui_append_cell_safe(&last->text, ev->text, strlen(ev->text));
            stream = true;
        } else if (!strcmp(ev->kind, "tool_start")) {
            urgent = true;
            if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            Entry *te = tui_push_entry(t, ENT_TOOL);
            snprintf(te->name, sizeof(te->name), "%s", ev->tool ? ev->tool : "tool");
            if (ev->text) tui_format_tool_summary(ev->text, te->summary, sizeof(te->summary));
            te->running = true; te->ok = true;
        } else if (!strcmp(ev->kind, "tool_end")) {
            urgent = true;
            Entry *te = NULL;
            for (size_t k = t->n_entries; k > 0; k--) {
                if (t->entries[k - 1].kind == ENT_TOOL && t->entries[k - 1].running) { te = &t->entries[k - 1]; break; }
            }
            if (!te) te = tui_push_entry(t, ENT_TOOL);
            te->running = false; te->ok = ev->ok;
            if (ev->text) {
                size_t len = strlen(ev->text);
                if (len > MAX_TOOL_OUTPUT) {
                    tui_append_cell_safe(&te->text, ev->text, MAX_TOOL_OUTPUT);
                    buf_printf(&te->text, "\n... [truncated %zu bytes]", len - MAX_TOOL_OUTPUT);
                } else {
                    tui_append_cell_safe(&te->text, ev->text, len);
                }
            }
        } else if (!strcmp(ev->kind, "status") && ev->text) {
            urgent = true;
            Entry *se = tui_push_entry(t, ENT_STATUS);
            tui_append_cell_safe(&se->text, ev->text, strlen(ev->text));
        } else if (!strcmp(ev->kind, "error") && ev->text) {
            urgent = true;
            tui_add_notice(t, ev->text, 2);
        }
    }
    for (size_t i = 0; i < n; i++) { free(local[i].kind); free(local[i].text); free(local[i].tool); }
    free(local);
    if (open_app) {
        urgent = true;
        tui_modal_clear(&t->modal);
        Modal *m = &t->modal;
        m->type = MODAL_APPROVAL;
        m->app_net = rc_app.is_network;
        m->app_esc = rc_app.is_escalation;
        m->app_remember = t->s->cfg.remember_tool_approvals;
        snprintf(m->app_tool, sizeof(m->app_tool), "%s", rt);
        snprintf(m->app_summary, sizeof(m->app_summary), "%s", rs);
        snprintf(m->app_detail, sizeof(m->app_detail), "%s", rd);
        const char *def = t->s->cfg.default_selected_permission ? t->s->cfg.default_selected_permission : "allow";
        m->app_sel = !strcasecmp(def, "deny") ? (m->app_remember ? 2 : 1) : 0;
        m->app_armed_ms = now_ms() + DIALOG_ARM_MS;
    }
    if (out_urgent) *out_urgent = urgent;
    if (out_stream) *out_stream = stream;
}

static bool is_unbracketed_drop_chunk(const unsigned char *buf, size_t len) {
    if (len < 6) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = buf[i];
        if (c == 0x1b) return false;
        if (c < 0x20 && c != '\t' && c != '\r' && c != '\n') return false;
        if (c == 0x7f) return false;
    }
    return true;
}

int tui_run(AgentSession *s, const char *initial_prompt, const ImageAttachment *imgs, size_t n_imgs,
            bool no_alt_screen, bool no_mouse, bool ascii_only) {
    if (!s) return -1;
    TuiState t; memset(&t, 0, sizeof(t));
    t.s = s; t.alt_screen = !no_alt_screen; t.mouse_on = !no_mouse; t.ascii_only = ascii_only;
    t.running = true; t.expand_thinking = true;
    t.sel_entry = -1; t.active_subagent = -1; t.sub_follow = true; t.hist_idx = -1; t.desired_col = -1; t.editing_queue_idx = -1;
    t.cancel_ptr = s->tctx.cancel_flag ? s->tctx.cancel_flag : &t.cancel_local;
    s->tctx.cancel_flag = t.cancel_ptr;
    t.bg_ptr = &t.bg_local;
    s->tctx.bg_flag = t.bg_ptr;
    s->ev_cb = tui_ev_cb; s->ev_ctx = &t;
    s->tctx.approve_cb = tui_approve_cb; s->tctx.approve_ctx = &t;

    buf_init(&t.prompt); buf_init(&t.hist_draft); buf_init(&t.stash); buf_init(&t.out_buf);
    buf_reserve(&t.out_buf, RENDER_BUF_INIT);
    pthread_mutex_init(&t.mu, NULL); pthread_cond_init(&t.app_cv, NULL);
    t.ev_pipe[0] = t.ev_pipe[1] = -1;
    if (pipe(t.ev_pipe) != 0 || pipe(g_win_pipe) != 0) {
        if (t.ev_pipe[0] >= 0) close(t.ev_pipe[0]);
        if (t.ev_pipe[1] >= 0) close(t.ev_pipe[1]);
        if (g_win_pipe[0] >= 0) close(g_win_pipe[0]);
        if (g_win_pipe[1] >= 0) close(g_win_pipe[1]);
        g_win_pipe[0] = g_win_pipe[1] = -1;
        pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
        buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf);
        return -1;
    }
    set_nb(t.ev_pipe[0]); set_nb(t.ev_pipe[1]); set_nb(g_win_pipe[0]); set_nb(g_win_pipe[1]);
    tui_tildify_path(s->tctx.cwd, t.cwd_disp, sizeof(t.cwd_disp));
    tui_refresh_git_branch(&t);
    if (s->session_file[0]) session_stream_events(s->session_file, tui_load_entry_cb, &t);

    struct sigaction sa_w = {0}, old_w = {0}, sa_t = {0}, old_t = {0}, old_h = {0};
    sa_w.sa_handler = on_winch; sigaction(SIGWINCH, &sa_w, &old_w);
    sa_t.sa_handler = on_term_sig; sigaction(SIGTERM, &sa_t, &old_t); sigaction(SIGHUP, &sa_t, &old_h);
    update_winsz(&t); term_enter(&t);

    if (initial_prompt && *initial_prompt) {
        ImageAttachment *ic = n_imgs && imgs ? (ImageAttachment *)calloc(n_imgs, sizeof(ImageAttachment)) : NULL;
        for (size_t i = 0; i < n_imgs && ic; i++) {
            ic[i].path = bs_strdup(imgs[i].path); ic[i].mime = bs_strdup(imgs[i].mime); ic[i].b64 = bs_strdup(imgs[i].b64);
        }
        tui_start_turn(&t, initial_prompt, ic, n_imgs);
    }

    unsigned char inbuf[4096]; size_t inlen = 0; bool in_paste = false;
    Buf paste_buf; buf_init(&paste_buf);
    bool need_render = true, stream_dirty = false;
    uint64_t last_render_ms = 0, last_tick_ms = now_ms();
    while (t.running && !g_sig_quit) {
        uint64_t now = now_ms();
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch && now >= t.modal.app_hot_exp_ms) {
            char hc = t.modal.app_hot_ch; t.modal.app_hot_ch = 0;
            tui_resolve_app_hotkey(&t, hc, now);
            need_render = true;
        }
        if (stream_dirty && (!t.busy || now - last_render_ms >= 16)) need_render = true;
        if (need_render) {
            tui_render_ui(&t);
            last_render_ms = now_ms();
            need_render = false;
            stream_dirty = false;
        }
        now = now_ms();
        int to_ms = -1;
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch) {
            uint64_t rem = t.modal.app_hot_exp_ms > now ? t.modal.app_hot_exp_ms - now : 0;
            to_ms = (int)(rem > 100 ? 100 : rem);
        } else if (stream_dirty) {
            uint64_t el = now - last_render_ms;
            to_ms = el >= 16 ? 0 : (int)(16 - el);
        } else if (t.busy) {
            uint64_t el = now - last_tick_ms;
            to_ms = el >= 100 ? 0 : (int)(100 - el);
        }
        struct pollfd pfds[3] = {{STDIN_FILENO, POLLIN, 0}, {g_win_pipe[0], POLLIN, 0}, {t.ev_pipe[0], POLLIN, 0}};
        if (poll(pfds, 3, to_ms) < 0 && errno == EINTR) continue;
        now = now_ms();
        if (t.busy && now - last_tick_ms >= 100) { t.tick++; last_tick_ms = now; need_render = true; }
        if (pfds[1].revents & POLLIN) { char wb[32]; while (read(g_win_pipe[0], wb, sizeof(wb)) > 0) {} update_winsz(&t); need_render = true; }
        if (pfds[2].revents & POLLIN) {
            bool urgent = false, stream = false;
            drain_worker_events(&t, &urgent, &stream);
            if (urgent) need_render = true;
            else if (stream) stream_dirty = true;
        }
        if (pfds[0].revents & POLLIN) {
            ssize_t r = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen);
            if (r > 0) {
                need_render = true;
                inlen += (size_t)r;
                if (inlen == 1 && inbuf[0] == 0x1b) {
                    struct pollfd sp = {STDIN_FILENO, POLLIN, 0};
                    if (poll(&sp, 1, 15) > 0) {
                        ssize_t r2 = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen);
                        if (r2 > 0) inlen += (size_t)r2;
                    }
                }
                size_t pos = 0;
                while (pos < inlen) {
                    if (in_paste) {
                        const unsigned char *endp = (const unsigned char *)memmem(inbuf + pos, inlen - pos, "\x1b[201~", 6);
                        if (endp) {
                            size_t chunk = (size_t)(endp - (inbuf + pos));
                            if (paste_buf.len + chunk <= 262144) buf_push(&paste_buf, (const char *)(inbuf + pos), chunk);
                            pos = (size_t)(endp - inbuf) + 6;
                            in_paste = false;
                            tui_handle_paste(&t, paste_buf.data ? paste_buf.data : "", paste_buf.len);
                            buf_clear(&paste_buf);
                            continue;
                        }
                        size_t tail = inlen - pos, keep = 0;
                        for (size_t k = 1; k <= 5 && k <= tail; k++) {
                            if (inbuf[inlen - k] == 0x1b && memcmp(inbuf + inlen - k, "\x1b[201~", k) == 0) { keep = k; break; }
                        }
                        size_t take = tail - keep;
                        if (take > 0 && paste_buf.len + take <= 262144) buf_push(&paste_buf, (const char *)(inbuf + pos), take);
                        pos = inlen - keep;
                        break;
                    }
                    if (pos == 0 && t.modal.type == MODAL_NONE && t.focus == 0 &&
                        is_unbracketed_drop_chunk(inbuf, inlen) &&
                        tui_try_attach_image_paths(&t, (const char *)inbuf, inlen)) {
                        pos = inlen;
                        break;
                    }
                    KeyEv kev;
                    if (!tui_parse_next_key(inbuf, &pos, inlen, &kev)) break;
                    if (kev.code == K_PASTE_START) { in_paste = true; buf_clear(&paste_buf); continue; }
                    tui_handle_key(&t, &kev);
                }
                if (pos < inlen) memmove(inbuf, inbuf + pos, inlen - pos);
                inlen -= pos;
            }
        }
    }
    buf_free(&paste_buf);
    if (t.worker_active) {
        *t.cancel_ptr = 1;
        pthread_mutex_lock(&t.mu); t.app_dec = APPROVE_DENY; t.app_resolved = true;
        pthread_cond_broadcast(&t.app_cv); pthread_mutex_unlock(&t.mu);
        pthread_join(t.worker, NULL);
    }
    term_leave(&t);
    sigaction(SIGWINCH, &old_w, NULL); sigaction(SIGTERM, &old_t, NULL); sigaction(SIGHUP, &old_h, NULL);
    close(t.ev_pipe[0]); close(t.ev_pipe[1]); close(g_win_pipe[0]); close(g_win_pipe[1]);
    g_win_pipe[0] = g_win_pipe[1] = -1;
    pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
    for (size_t i = 0; i < t.n_evq; i++) { free(t.evq[i].kind); free(t.evq[i].text); free(t.evq[i].tool); }
    free(t.evq);
    tui_modal_clear(&t.modal); tui_entries_clear(&t); free(t.entries); free(t.spans); free(t.subagents);
    str_list_free(t.history, t.n_history); str_list_free(t.queue, t.n_queue);
    tui_drop_clear(&t); free(t.drop); tui_clear_imgs(&t);
    buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf);
    return 0;
}
