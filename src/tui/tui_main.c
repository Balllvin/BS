#include "bs_agent.h"

typedef struct { char g[4]; uint8_t gl, attr, rgb[6]; } TuiCell;
static const TuiCell TUI_BLANK = {{' ',0,0,0},1,0,{0}};
static int csi_num(const char *s, size_t *p, size_t end, int def) {
    if (*p >= end || !isdigit((unsigned char)s[*p])) return def;
    int v = 0; while (*p < end && isdigit((unsigned char)s[*p])) { if (v < 100000) v = v * 10 + (s[*p] - '0'); (*p)++; } return v;
}
static void apply_sgr(TuiCell *st, const char *s, size_t p, size_t end) {
    if (p == end) { memset(st, 0, sizeof(*st)); return; }
    while (p < end) {
        int n = csi_num(s, &p, end, 0);
        if (!n) memset(st, 0, sizeof(*st));
        else if (n == 1 || n == 3 || n == 4 || n == 9) st->attr |= (uint8_t)(n == 1 ? 4 : n == 3 ? 8 : n == 4 ? 16 : 32);
        else if ((n == 38 || n == 48) && p < end && s[p] == ';' && (++p, csi_num(s, &p, end, -1) == 2) && p < end && s[p] == ';') {
            uint8_t *dst = st->rgb + (n == 38 ? 0 : 3); st->attr |= (uint8_t)(n == 38 ? 1 : 2);
            for (int k = 0; k < 3; k++) { if (p < end && s[p] == ';') p++; int v = csi_num(s, &p, end, 0); dst[k] = (uint8_t)(v > 255 ? 255 : v); }
        }
        while (p < end && s[p] != ';') p++;
        if (p < end && s[p] == ';') p++;
    }
}
static void emit_sgr_diff(Buf *out, TuiCell *cur, const TuiCell *w) {
    if (!memcmp(&cur->attr, &w->attr, 7)) return;
    if (cur->attr & ~w->attr) { buf_puts(out, "\x1b[0m"); memset(cur, 0, sizeof(*cur)); }
    static const uint8_t AB[4] = {4,8,16,32}; static const char *const AS[4] = {"\x1b[1m","\x1b[3m","\x1b[4m","\x1b[9m"};
    for (int k = 0; k < 4; k++) if ((w->attr & AB[k]) && !(cur->attr & AB[k])) buf_puts(out, AS[k]);
    if ((w->attr & 1) && (!(cur->attr & 1) || memcmp(cur->rgb, w->rgb, 3))) buf_printf(out, "\x1b[38;2;%u;%u;%um", w->rgb[0], w->rgb[1], w->rgb[2]);
    if ((w->attr & 2) && (!(cur->attr & 2) || memcmp(cur->rgb + 3, w->rgb + 3, 3))) buf_printf(out, "\x1b[48;2;%u;%u;%um", w->rgb[3], w->rgb[4], w->rgb[5]);
    memcpy(&cur->attr, &w->attr, 7);
}
void tui_flush_frame(TuiState *t) {
    Buf *out = &t->out_buf; if (t->cols <= 0 || t->rows <= 0) return;
    int w = t->cols, h = t->rows;
    if ((size_t)w > 200000U / (size_t)h) { Buf raw; buf_init(&raw); buf_puts(&raw, "\x1b[?2026h\x1b[0m\x1b[H"); if (out->data && out->len) buf_push(&raw, out->data, out->len); buf_puts(&raw, "\x1b[?2026l"); tui_write_all(STDOUT_FILENO, raw.data, raw.len); buf_free(out); *out = raw; t->prev_cols = 0; return; }
    size_t n = (size_t)w * (size_t)h;
    if (n > t->cells_cap) { if (!(t->prev_cells = realloc(t->prev_cells, n * sizeof(TuiCell))) || !(t->cur_cells = realloc(t->cur_cells, n * sizeof(TuiCell)))) abort(); t->cells_cap = n; t->prev_cols = 0; }
    TuiCell *cur = (TuiCell *)t->cur_cells, *prev = (TuiCell *)t->prev_cells, st = {0}, cur_st = {0};
    for (size_t i = 0; i < n; i++) cur[i] = TUI_BLANK;
    const char *src = out->data ? out->data : ""; size_t slen = out->len; int r = 0, c = 0, cur_r = -1, cur_c = -1;
    for (size_t i = 0; i < slen; ) {
        unsigned char ch = (unsigned char)src[i];
        if (ch == 0x1b && i + 1 < slen && src[i + 1] == '[') {
            size_t j = i + 2, p = i + 2; while (j < slen && !((unsigned char)src[j] >= '@' && (unsigned char)src[j] <= '~')) j++;
            if (j >= slen) break;
            if (src[j] == 'H') { int rr = csi_num(src, &p, j, 1); if (p < j && src[p] == ';') p++; r = rr - 1; c = csi_num(src, &p, j, 1) - 1; }
            else if (src[j] == 'm') apply_sgr(&st, src, p, j);
            i = j + 1; continue;
        }
        if (ch < 0x20 || ch == 0x7f) { i++; continue; }
        size_t nx = tui_utf8_next(src, slen, i), gl = nx - i;
        if (gl >= 1 && gl <= 4 && r >= 0 && r < h && c >= 0 && c < w) { TuiCell *d = &cur[(size_t)r * (size_t)w + (size_t)c]; *d = st; d->gl = (uint8_t)gl; memcpy(d->g, src + i, gl); }
        c++; i = nx;
    }
    bool full = (t->prev_cols != w || t->prev_rows != h), wrote = false;
    buf_clear(out); buf_puts(out, "\x1b[?2026h\x1b[0m");
    for (int y = 0; y < h; y++) {
        const TuiCell *cr = cur + (size_t)y * (size_t)w, *pr = prev + (size_t)y * (size_t)w;
        int row_end = w; while (row_end > 0 && !memcmp(&cr[row_end - 1], &TUI_BLANK, sizeof(TuiCell))) row_end--;
        for (int x = 0; x < w; x++) {
            if (!full && !memcmp(&cr[x], &pr[x], sizeof(TuiCell))) continue;
            wrote = true; if (cur_r != y || cur_c != x) tui_b_mv(out, y + 1, x + 1);
            if (x >= row_end) { emit_sgr_diff(out, &cur_st, &TUI_BLANK); buf_puts(out, "\x1b[K"); cur_r = -1; cur_c = -1; break; }
            emit_sgr_diff(out, &cur_st, &cr[x]); buf_push(out, cr[x].g, cr[x].gl);
            if (x == w - 1) { cur_r = -1; cur_c = -1; } else { cur_r = y; cur_c = x + 1; }
        }
    }
    if (!wrote) { buf_clear(out); return; }
    if (cur_st.attr) buf_puts(out, "\x1b[0m");
    buf_puts(out, "\x1b[?2026l"); tui_write_all(STDOUT_FILENO, out->data, out->len);
    t->prev_cells = cur; t->cur_cells = prev; t->prev_cols = w; t->prev_rows = h;
}

static int g_win_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_sig_quit = 0, g_term_active = 0, g_term_alt = 0, g_tio_ok = 0;
static struct termios g_orig_tio;

static void term_emergency_restore(void) {
    if (!g_term_active) return;
    g_term_active = 0;
    static const char seq[] = "\x1b[?2026l\x1b[?1006l\x1b[?1002l\x1b[?2004l\x1b[?25h\x1b[0m";
    ssize_t r = write(STDOUT_FILENO, seq, sizeof(seq) - 1); (void)r;
    if (g_term_alt) { r = write(STDOUT_FILENO, "\x1b[?1049l", 8); (void)r; }
    if (g_tio_ok) tcsetattr(STDIN_FILENO, TCSANOW, &g_orig_tio);
}
static void on_winch(int s) { (void)s; int sv = errno; if (g_win_pipe[1] >= 0) { char b = 'W'; ssize_t r = write(g_win_pipe[1], &b, 1); (void)r; } errno = sv; }
static void on_term_sig(int s) { (void)s; int sv = errno; g_sig_quit = 1; if (g_win_pipe[1] >= 0) { char b = 'Q'; ssize_t r = write(g_win_pipe[1], &b, 1); (void)r; } errno = sv; }
static void on_fatal_sig(int s) { term_emergency_restore(); raise(s); }
static void set_nb(int fd) { int fl = fcntl(fd, F_GETFL, 0); if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK); }

static void term_enter(TuiState *t) {
    static bool atexit_reg = false;
    if (!atexit_reg) { atexit(term_emergency_restore); atexit_reg = true; }
    if (tcgetattr(STDIN_FILENO, &t->orig_tio) == 0) {
        t->tio_saved = true; g_orig_tio = t->orig_tio; g_tio_ok = 1;
        struct termios raw = t->orig_tio;
        raw.c_iflag &= (tcflag_t)~(ICRNL | IXON | INLCR | IGNCR);
        raw.c_lflag &= (tcflag_t)~(ECHO | ICANON | ISIG | IEXTEN);
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }
    g_term_alt = t->alt_screen ? 1 : 0; g_term_active = 1;
    Buf b; buf_init(&b);
    if (t->alt_screen) buf_puts(&b, "\x1b[?1049h");
    buf_puts(&b, "\x1b[?25l\x1b[?2004h");
    if (t->mouse_on) buf_puts(&b, "\x1b[?1000h\x1b[?1002h\x1b[?1006h");
    tui_write_all(STDOUT_FILENO, b.data, b.len); buf_free(&b);
}

static void term_leave(TuiState *t) {
    g_term_active = 0; g_tio_ok = 0;
    Buf b; buf_init(&b); buf_puts(&b, "\x1b[?2026l");
    if (t->mouse_on) buf_puts(&b, "\x1b[?1006l\x1b[?1002l\x1b[?1000l");
    buf_puts(&b, "\x1b[?2004l\x1b[?25h\x1b[0m");
    if (t->alt_screen) buf_puts(&b, "\x1b[?1049l");
    tui_write_all(STDOUT_FILENO, b.data, b.len); buf_free(&b);
    if (t->tio_saved) tcsetattr(STDIN_FILENO, TCSAFLUSH, &t->orig_tio);
}

static void update_winsz(TuiState *t) {
    struct winsize ws;
    if ((ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 || ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) && ws.ws_col > 0 && ws.ws_row > 0) { t->cols = ws.ws_col; t->rows = ws.ws_row; }
    else if (t->cols <= 0 || t->rows <= 0) { t->cols = 80; t->rows = 24; }
}

static void push_uiev_evq(TuiChatEvq *cev, const UiEv *src, char sb) {
    if (!cev || !cev->owner) return;
    TuiState *t = cev->owner;
    pthread_mutex_lock(&t->mu);
    if (cev->n_evq == cev->cap_evq) {
        cev->cap_evq = cev->cap_evq ? cev->cap_evq * 2 : 32;
        cev->evq = (UiEv *)realloc(cev->evq, cev->cap_evq * sizeof(UiEv));
    }
    cev->evq[cev->n_evq++] = *src;
    pthread_mutex_unlock(&t->mu);
    if (t->ev_pipe[1] >= 0) { ssize_t w = write(t->ev_pipe[1], &sb, 1); (void)w; }
}

static void tui_agent_ev_cb(const AgentUiEvent *ev, void *ctx) {
    TuiChatEvq *cev = (TuiChatEvq *)ctx;
    if (!ev || !ev->kind || !cev || !cev->owner) return;
    UiEv q = {0};
    q.kind = bs_strdup(ev->kind);
    q.text = ev->text ? bs_strdup(ev->text) : NULL;
    q.tool = ev->tool ? bs_strdup(ev->tool) : NULL;
    q.ok = ev->ok;
    if (ev->stats) { q.stats = *ev->stats; q.has_stats = true; }
    push_uiev_evq(cev, &q, 'E');
}

static void cond_wait_100ms(pthread_cond_t *cv, pthread_mutex_t *mu) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += 100000000L; if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; } (void)pthread_cond_timedwait(cv, mu, &ts);
}
static ApprovalDecision tui_approve_cb(const ApprovalRequest *req, void *ctx) {
    TuiChatEvq *cev = (TuiChatEvq *)ctx; TuiState *t = cev ? cev->owner : NULL;
    if (!t || !__atomic_load_n(&t->running, __ATOMIC_ACQUIRE) || __atomic_load_n(&cev->cancel_flag, __ATOMIC_ACQUIRE)) return APPROVE_DENY;
    pthread_mutex_lock(&t->mu);
    while (t->app_waiting && __atomic_load_n(&t->running, __ATOMIC_ACQUIRE) && !__atomic_load_n(&cev->cancel_flag, __ATOMIC_ACQUIRE))
        cond_wait_100ms(&t->app_cv, &t->mu);
    if (!__atomic_load_n(&t->running, __ATOMIC_ACQUIRE) || __atomic_load_n(&cev->cancel_flag, __ATOMIC_ACQUIRE)) { pthread_mutex_unlock(&t->mu); return APPROVE_DENY; }
    snprintf(t->app_req_tool, sizeof(t->app_req_tool), "%s", req && req->tool ? req->tool : "tool");
    snprintf(t->app_req_sum, sizeof(t->app_req_sum), "%s", req && req->summary ? req->summary : "");
    snprintf(t->app_req_det, sizeof(t->app_req_det), "%s", req && req->detail ? req->detail : "");
    t->app_req = (ApprovalRequest){ t->app_req_tool, t->app_req_sum, t->app_req_det, req ? req->is_network : false, req ? req->is_escalation : false };
    t->app_ev = cev; t->app_resolved = false; t->app_waiting = true;
    if (t->ev_pipe[1] >= 0) { char b = 'A'; ssize_t w = write(t->ev_pipe[1], &b, 1); (void)w; }
    while (!t->app_resolved && __atomic_load_n(&t->running, __ATOMIC_ACQUIRE) && !__atomic_load_n(&cev->cancel_flag, __ATOMIC_ACQUIRE)) cond_wait_100ms(&t->app_cv, &t->mu);
    ApprovalDecision d = t->app_resolved ? t->app_dec : APPROVE_DENY;
    t->app_waiting = false; t->app_ev = NULL; pthread_cond_broadcast(&t->app_cv);
    pthread_mutex_unlock(&t->mu);
    return d;
}

typedef struct { TuiChatEvq *cev; char *prompt; ImageAttachment *imgs; size_t n_imgs; } TurnArgs;

static void free_turn_imgs(ImageAttachment *imgs, size_t n_imgs) {
    for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]);
    free(imgs);
}

static void *turn_worker(void *arg) {
    TurnArgs *ta = (TurnArgs *)arg; TuiChatEvq *cev = ta->cev;
    Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
    int rc = agent_run_turn(cev->s, ta->prompt, ta->imgs, ta->n_imgs, &out, &code);
    buf_free(&out); free(ta->prompt); free_turn_imgs(ta->imgs, ta->n_imgs); free(ta);
    UiEv q = { .is_done = true, .rc = rc, .code = code };
    if (cev->s->last_stats.has_stats) { q.stats = cev->s->last_stats; q.has_stats = true; }
    push_uiev_evq(cev, &q, 'D'); return NULL;
}

void tui_cancel_turn(TuiState *t) {
    if (!t) return;
    if (t->cancel_ptr) __atomic_store_n(t->cancel_ptr, 1, __ATOMIC_RELEASE);
    pthread_mutex_lock(&t->mu);
    bool deny_app = (t->app_waiting && (!t->app_ev || t->app_ev == t->active_ev));
    if (deny_app) { t->app_dec = APPROVE_DENY; t->app_resolved = true; }
    pthread_cond_broadcast(&t->app_cv);
    pthread_mutex_unlock(&t->mu);
    if (deny_app && t->modal.type == MODAL_APPROVAL) tui_modal_clear(&t->modal);
}

bool tui_start_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs) {
    if (!t || t->busy) { free_turn_imgs(imgs, n_imgs); return false; }
    const char *prompt_txt = text ? text : "", *chk = prompt_txt;
    while (*chk && isspace((unsigned char)*chk)) chk++;
    if (!*chk && n_imgs == 0) { free_turn_imgs(imgs, n_imgs); return false; }
    tui_bind_active_ev(t);
    if (!t->active_ev) { free_turn_imgs(imgs, n_imgs); return false; }
    __atomic_store_n(t->cancel_ptr, 0, __ATOMIC_RELEASE); t->send_on_idle = -1;
    if (t->bg_ptr) __atomic_store_n(t->bg_ptr, 0, __ATOMIC_RELEASE);
    t->s->ev_cb = tui_agent_ev_cb; t->s->ev_ctx = t->active_ev;
    t->s->tctx.approve_cb = tui_approve_cb; t->s->tctx.approve_ctx = t->active_ev;
    t->s->tctx.cancel_flag = t->cancel_ptr; t->s->tctx.bg_flag = t->bg_ptr;

    char abuf[64] = "";
    if (n_imgs > 0) {
        size_t ni = 0, np = 0; tui_count_attach_kinds(imgs, n_imgs, &ni, &np);
        tui_format_attach_noun(ni, np, true, abuf, sizeof(abuf));
    }
    TurnArgs *ta = (TurnArgs *)calloc(1, sizeof(*ta));
    if (!ta) { free_turn_imgs(imgs, n_imgs); return false; }
    ta->cev = t->active_ev; ta->prompt = bs_strdup(prompt_txt); ta->imgs = imgs; ta->n_imgs = n_imgs;
    t->scroll_from_bottom = 0; t->busy = true; t->turn_start_ms = now_ms();
    pthread_attr_t attr; bool has_attr = (pthread_attr_init(&attr) == 0);
    if (has_attr) pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    int prc = pthread_create(&t->worker, has_attr ? &attr : NULL, turn_worker, ta);
    if (has_attr) pthread_attr_destroy(&attr);
    if (prc != 0) {
        t->busy = false; free(ta->prompt); free_turn_imgs(ta->imgs, ta->n_imgs); free(ta);
        tui_add_notice(t, "failed to start turn thread", 2); return false;
    }
    t->worker_active = true;
    Entry *ue = tui_push_entry(t, ENT_USER);
    if (n_imgs > 0) {
        if (*prompt_txt) { tui_append_cell_safe(&ue->text, prompt_txt, strlen(prompt_txt)); buf_printf(&ue->text, "  [%s]", abuf); }
        else buf_printf(&ue->text, "[%s]", abuf);
    } else tui_append_cell_safe(&ue->text, prompt_txt, strlen(prompt_txt));
    return true;
}

void tui_apply_approval(TuiState *t, ApprovalDecision dec) {
    pthread_mutex_lock(&t->mu); t->app_dec = dec; t->app_resolved = true;
    pthread_cond_broadcast(&t->app_cv); pthread_mutex_unlock(&t->mu);
    if (t->modal.type == MODAL_APPROVAL) tui_modal_clear(&t->modal);
}

#define SWP(T, a, b) do { T _tmp = (a); (a) = (b); (b) = _tmp; } while (0)
static void swap_bg_slot(TuiState *t, TuiBgChat *bg) {
    SWP(AgentSession *, t->s, bg->s); SWP(TuiChatEvq *, t->active_ev, bg->ev); SWP(bool, t->owns_active_session, bg->owns_session);
    SWP(Entry *, t->entries, bg->entries); SWP(size_t, t->n_entries, bg->n_entries); SWP(size_t, t->cap_entries, bg->cap_entries);
    SWP(SubagentView *, t->subagents, bg->subagents); SWP(size_t, t->n_subagents, bg->n_subagents); SWP(size_t, t->cap_subagents, bg->cap_subagents);
    SWP(char **, t->queue, bg->queue); SWP(size_t, t->n_queue, bg->n_queue);
    SWP(pthread_t, t->worker, bg->worker); SWP(bool, t->worker_active, bg->worker_active); SWP(bool, t->busy, bg->busy);
    SWP(uint64_t, t->turn_start_ms, bg->turn_start_ms); SWP(size_t, t->scroll_from_bottom, bg->scroll_from_bottom);
    SWP(int64_t, t->send_on_idle, bg->send_on_idle); SWP(int64_t, t->editing_queue_idx, bg->editing_queue_idx);
    if (t->active_ev) { t->cancel_ptr = &t->active_ev->cancel_flag; t->bg_ptr = &t->active_ev->bg_flag; } else { t->cancel_ptr = &t->cancel_local; t->bg_ptr = &t->bg_local; }
}
#undef SWP

static bool drain_evq_into_active(TuiState *t, UiEv *local, size_t n, bool is_bg, bool *out_urgent, bool *out_stream) {
    (void)is_bg; bool urgent = false, stream = false, saw_done = false;
    for (size_t i = 0; i < n; i++) {
        UiEv *ev = &local[i];
        if (ev->has_stats && (!ev->kind || strncmp(ev->kind, "subagent_", 9) != 0)) { t->s->last_stats = ev->stats; urgent = true; }
        if (ev->is_done) {
            urgent = true; saw_done = true;
            if (t->worker_active) { pthread_join(t->worker, NULL); t->worker_active = false; }
            t->busy = false; tui_subagent_finish_active(t);
            if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            if (t->s->tctx.todos_json && *t->s->tctx.todos_json) { Entry *pe = tui_push_entry(t, ENT_PLAN); buf_puts(&pe->text, t->s->tctx.todos_json); }
            if (ev->rc != 0 && ev->code != LLM_OK && ev->code != LLM_INTERRUPTED) { char em[128]; snprintf(em, sizeof(em), "Turn ended (%s)", llm_error_code_str(ev->code)); tui_add_notice(t, em, 2); }
            if (t->bg_ptr) __atomic_store_n(t->bg_ptr, 0, __ATOMIC_RELEASE);
            if (t->send_on_idle >= 0) { size_t si = (size_t)t->send_on_idle; t->send_on_idle = -1; if (si < t->n_queue) tui_queue_start_idx(t, si); continue; }
            if (t->n_queue > 0 && !(t->cancel_ptr && __atomic_load_n(t->cancel_ptr, __ATOMIC_ACQUIRE)) && ev->code != LLM_INTERRUPTED) {
                bool fatal = (ev->code == LLM_AUTH_FAILED || ev->code == LLM_PAYMENT_REQUIRED);
                if (!fatal) tui_queue_start_idx(t, 0);
                else { tui_queue_persist(t); tui_add_notice(t, "Queued prompts paused (fix auth/billing, then click [Send] or /queue send)", 1); }
            }
            continue;
        }
        if (tui_subagent_handle_event(t, ev)) {
            if (!strcmp(ev->kind, "subagent_delta") || !strcmp(ev->kind, "subagent_thinking") || !strcmp(ev->kind, "subagent_stats")) stream = true;
            else urgent = true;
            continue;
        }
        if ((!strcmp(ev->kind, "delta") || !strcmp(ev->kind, "thinking")) && ev->text) {
            EntryKind ek = !strcmp(ev->kind, "delta") ? ENT_ASST : ENT_THOUGHT;
            Entry *last = t->n_entries ? &t->entries[t->n_entries - 1] : NULL;
            if (!last || last->kind != ek) { last = tui_push_entry(t, ek); last->open = true; }
            tui_append_cell_safe(&last->text, ev->text, strlen(ev->text)); stream = true;
        } else if (!strcmp(ev->kind, "tool_start")) {
            urgent = true;
            if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            Entry *te = tui_push_entry(t, ENT_TOOL); snprintf(te->name, sizeof(te->name), "%s", ev->tool ? ev->tool : "tool");
            if (ev->text) tui_format_tool_summary(ev->text, te->summary, sizeof(te->summary));
            te->running = true; te->ok = true;
        } else if (!strcmp(ev->kind, "tool_end")) {
            urgent = true; Entry *te = NULL;
            for (size_t k = t->n_entries; k > 0; k--) if (t->entries[k - 1].kind == ENT_TOOL && t->entries[k - 1].running) { te = &t->entries[k - 1]; break; }
            if (!te) te = tui_push_entry(t, ENT_TOOL);
            te->running = false; te->ok = ev->ok;
            if (ev->text) tui_append_trunc(&te->text, ev->text, strlen(ev->text));
        } else if (!strcmp(ev->kind, "status") && ev->text) {
            urgent = true; Entry *se = tui_push_entry(t, ENT_STATUS); tui_append_cell_safe(&se->text, ev->text, strlen(ev->text));
        } else if (!strcmp(ev->kind, "error") && ev->text) { urgent = true; tui_add_notice(t, ev->text, 2); }
    }
    for (size_t i = 0; i < n; i++) { free(local[i].kind); free(local[i].text); free(local[i].tool); }
    free(local);
    if (out_urgent && urgent) *out_urgent = true;
    if (out_stream && stream) *out_stream = true;
    return saw_done;
}

void tui_drain_worker_events(TuiState *t, bool *out_urgent, bool *out_stream) {
    char drain[128];
    if (t->ev_pipe[0] >= 0) while (read(t->ev_pipe[0], drain, sizeof(drain)) > 0) {}
    UiEv *local = NULL, *leg = NULL; size_t n = 0, n_leg = 0; bool open_app = false, urgent = false, stream = false;
    ApprovalRequest rc_app = {0}; char rt[64], rs[256], rd[1024];

    pthread_mutex_lock(&t->mu);
    if (t->active_ev && t->active_ev->n_evq > 0) { local = t->active_ev->evq; n = t->active_ev->n_evq; t->active_ev->evq = NULL; t->active_ev->n_evq = t->active_ev->cap_evq = 0; }
    if (t->n_evq > 0) { leg = t->evq; n_leg = t->n_evq; t->evq = NULL; t->n_evq = t->cap_evq = 0; }
    if (t->app_waiting && !t->app_resolved && !(t->app_ev && __atomic_load_n(&t->app_ev->cancel_flag, __ATOMIC_ACQUIRE)) && t->modal.type != MODAL_APPROVAL) {
        open_app = true; snprintf(rt, sizeof(rt), "%s", t->app_req_tool); snprintf(rs, sizeof(rs), "%s", t->app_req_sum); snprintf(rd, sizeof(rd), "%s", t->app_req_det); rc_app = t->app_req;
    }
    pthread_mutex_unlock(&t->mu);

    if (n > 0) (void)drain_evq_into_active(t, local, n, false, &urgent, &stream);
    if (n_leg > 0) (void)drain_evq_into_active(t, leg, n_leg, false, &urgent, &stream);
    if (t->running && !t->busy && t->s && t->modal.type != MODAL_APPROVAL && !open_app && t->send_on_idle < 0 && t->n_queue == 0 &&
        !(t->cancel_ptr && __atomic_load_n(t->cancel_ptr, __ATOMIC_ACQUIRE)) && bs_agent_has_undelivered_subs(t->s)) {
        (void)tui_start_turn(t, "[Subagent completed — review its delivered result and continue.]", NULL, 0); urgent = true;
    }

    for (size_t bi = 0; bi < t->n_bg_chats; bi++) {
        TuiBgChat *bg = t->bg_chats[bi]; if (!bg || !bg->ev) continue;
        UiEv *blocal = NULL; size_t bn = 0;
        pthread_mutex_lock(&t->mu);
        if (bg->ev->n_evq > 0) { blocal = bg->ev->evq; bn = bg->ev->n_evq; bg->ev->evq = NULL; bg->ev->n_evq = bg->ev->cap_evq = 0; }
        pthread_mutex_unlock(&t->mu);
        bool bg_undeliv = (t->running && !bg->busy && bg->s && bg->send_on_idle < 0 && bg->n_queue == 0 &&
                           !__atomic_load_n(&bg->ev->cancel_flag, __ATOMIC_ACQUIRE) && bs_agent_has_undelivered_subs(bg->s));
        if (bn > 0 || bg_undeliv) {
            bool bg_urg = false, bg_str = false, bg_done = false;
            swap_bg_slot(t, bg);
            if (bn > 0) bg_done = drain_evq_into_active(t, blocal, bn, true, &bg_urg, &bg_str);
            if (t->running && !t->busy && t->s && t->send_on_idle < 0 && t->n_queue == 0 &&
                !(t->cancel_ptr && __atomic_load_n(t->cancel_ptr, __ATOMIC_ACQUIRE)) && bs_agent_has_undelivered_subs(t->s)) {
                (void)tui_start_turn(t, "[Subagent completed — review its delivered result and continue.]", NULL, 0); bg_urg = true;
            }
            tui_chat_first_prompt(t->entries, t->n_entries, bg->title, sizeof(bg->title));
            swap_bg_slot(t, bg);
            if (bg_done && !bg->busy) { char tb[160]; snprintf(tb, sizeof(tb), "Done: %.140s", bg->title[0] ? bg->title : "(chat)"); tui_set_toast(t, tb); urgent = true; }
            else if (bg_urg && t->modal.type == MODAL_PICKER && t->modal.dashboard) urgent = true;
        }
    }

    if (open_app) {
        urgent = true; tui_modal_clear(&t->modal); Modal *m = &t->modal;
        m->type = MODAL_APPROVAL; m->app_net = rc_app.is_network; m->app_esc = rc_app.is_escalation; m->app_remember = t->s->cfg.remember_tool_approvals;
        snprintf(m->app_tool, sizeof(m->app_tool), "%s", rt); snprintf(m->app_summary, sizeof(m->app_summary), "%s", rs); snprintf(m->app_detail, sizeof(m->app_detail), "%s", rd);
        const char *def = t->s->cfg.default_selected_permission ? t->s->cfg.default_selected_permission : "allow";
        m->app_sel = !strcasecmp(def, "deny") ? (m->app_remember ? 2 : 1) : 0; m->app_armed_ms = now_ms() + DIALOG_ARM_MS;
    }
    if (out_urgent) *out_urgent = urgent;
    if (out_stream) *out_stream = stream;
}

static bool is_unbracketed_drop_chunk(const unsigned char *buf, size_t len) {
    if (len < 6) return false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = buf[i];
        if (c == 0x1b || (c < 0x20 && c != '\t' && c != '\r' && c != '\n') || c == 0x7f) return false;
    }
    return true;
}

int tui_run(AgentSession *s, const char *initial_prompt, const ImageAttachment *imgs, size_t n_imgs,
            bool no_alt_screen, bool no_mouse, bool ascii_only) {
    if (!s) return -1;
    TuiState t; memset(&t, 0, sizeof(t));
    t.s = s; t.alt_screen = !no_alt_screen; t.mouse_on = !no_mouse; t.ascii_only = ascii_only;
    g_sig_quit = 0; t.running = true; t.expand_thinking = false;
    t.sel_entry = -1; t.active_subagent = -1; t.sub_follow = true; t.hist_idx = -1; t.desired_col = -1; t.editing_queue_idx = -1; t.send_on_idle = -1; t.psel_anchor = -1; signal(SIGPIPE, SIG_IGN);
    s->ev_cb = tui_agent_ev_cb; s->tctx.approve_cb = tui_approve_cb; s->tctx.approve_ctx = t.active_ev;
    tui_bind_active_ev(&t);

    buf_init(&t.prompt); buf_init(&t.hist_draft); buf_init(&t.stash); buf_init(&t.out_buf); buf_reserve(&t.out_buf, RENDER_BUF_INIT);
    pthread_mutex_init(&t.mu, NULL); pthread_cond_init(&t.app_cv, NULL);
    t.ev_pipe[0] = t.ev_pipe[1] = -1;
    if (pipe(t.ev_pipe) != 0 || pipe(g_win_pipe) != 0) {
        if (t.ev_pipe[0] >= 0) { close(t.ev_pipe[0]); }
        if (t.ev_pipe[1] >= 0) { close(t.ev_pipe[1]); }
        if (g_win_pipe[0] >= 0) { close(g_win_pipe[0]); }
        if (g_win_pipe[1] >= 0) { close(g_win_pipe[1]); }
        g_win_pipe[0] = g_win_pipe[1] = -1; tui_bg_chats_shutdown(&t);
        pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
        buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf); free(t.prev_cells); free(t.cur_cells);
        return -1;
    }
    set_nb(t.ev_pipe[0]); set_nb(t.ev_pipe[1]); set_nb(g_win_pipe[0]); set_nb(g_win_pipe[1]);
    fcntl(t.ev_pipe[0], F_SETFD, FD_CLOEXEC); fcntl(t.ev_pipe[1], F_SETFD, FD_CLOEXEC); fcntl(g_win_pipe[0], F_SETFD, FD_CLOEXEC); fcntl(g_win_pipe[1], F_SETFD, FD_CLOEXEC);
    tui_tildify_path(s->tctx.cwd, t.cwd_disp, sizeof(t.cwd_disp)); tui_refresh_git_branch(&t);
    if (s->session_file[0]) session_stream_events(s->session_file, tui_load_entry_cb, &t);
    if (t.s->resumed_interrupted) tui_add_notice(&t, "Previous turn was interrupted; any prior background subagents stopped.", 1);

    struct sigaction sa_w = {0}, old_w = {0}, sa_t = {0}, old_t = {0}, old_h = {0}, old_i = {0}, sa_f = {0};
    sa_w.sa_handler = on_winch; sa_w.sa_flags = SA_RESTART; sigaction(SIGWINCH, &sa_w, &old_w);
    sa_t.sa_handler = on_term_sig; sigaction(SIGTERM, &sa_t, &old_t); sigaction(SIGHUP, &sa_t, &old_h); sigaction(SIGINT, &sa_t, &old_i);
    sa_f.sa_handler = on_fatal_sig; sa_f.sa_flags = SA_RESETHAND;
    static const int fsigs[] = {SIGABRT, SIGSEGV, SIGBUS, SIGFPE, SIGILL};
    struct sigaction old_f[5]; for (size_t fi = 0; fi < 5; fi++) sigaction(fsigs[fi], &sa_f, &old_f[fi]);
    update_winsz(&t); term_enter(&t);

    if (initial_prompt && *initial_prompt) {
        ImageAttachment *ic = n_imgs && imgs ? (ImageAttachment *)calloc(n_imgs, sizeof(ImageAttachment)) : NULL;
        for (size_t i = 0; i < n_imgs && ic; i++) { ic[i].path = bs_strdup(imgs[i].path); ic[i].mime = bs_strdup(imgs[i].mime); ic[i].b64 = bs_strdup(imgs[i].b64); }
        tui_start_turn(&t, initial_prompt, ic, n_imgs);
    }

    unsigned char inbuf[4096]; size_t inlen = 0; bool in_paste = false, need_render = true, stream_dirty = false;
    Buf paste_buf; buf_init(&paste_buf);
    uint64_t last_render_ms = 0, last_tick_ms = now_ms();
    while (t.running && !g_sig_quit) {
        uint64_t now = now_ms();
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch && now >= t.modal.app_hot_exp_ms) {
            char hc = t.modal.app_hot_ch; t.modal.app_hot_ch = 0; tui_resolve_app_hotkey(&t, hc, now); need_render = true;
        }
        if (stream_dirty && (!t.busy || now - last_render_ms >= 16)) need_render = true;
        if (need_render) { tui_render_ui(&t); last_render_ms = now_ms(); need_render = false; stream_dirty = false; }
        now = now_ms();
        bool any_busy = t.busy || bs_agent_active_sub_count(t.s) > 0 || tui_bg_busy_count(&t) > 0;
        int to_ms = -1;
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch) { uint64_t rem = t.modal.app_hot_exp_ms > now ? t.modal.app_hot_exp_ms - now : 0; to_ms = (int)(rem > 100 ? 100 : rem); }
        else if (stream_dirty) { uint64_t el = now - last_render_ms; to_ms = el >= 16 ? 0 : (int)(16 - el); }
        else if (any_busy) { uint64_t el = now - last_tick_ms; to_ms = el >= 100 ? 0 : (int)(100 - el); }
        struct pollfd pfds[3] = {{STDIN_FILENO, POLLIN, 0}, {g_win_pipe[0], POLLIN, 0}, {t.ev_pipe[0], POLLIN, 0}};
        if (poll(pfds, 3, to_ms) < 0 && errno == EINTR) continue;
        now = now_ms();
        if (any_busy && now - last_tick_ms >= 100) { t.tick++; last_tick_ms = now; need_render = true; }
        if (pfds[1].revents & POLLIN) { char wb[32]; while (read(g_win_pipe[0], wb, sizeof(wb)) > 0) {} if (!g_sig_quit) { update_winsz(&t); t.prev_cols = 0; tui_reset_hitboxes(&t); t.drag_kind = 0; t.csel_active = false; need_render = true; } }
        if (pfds[2].revents & POLLIN) {
            bool urgent = false, stream = false;
            tui_drain_worker_events(&t, &urgent, &stream);
            if (urgent) { if (t.modal.type != MODAL_NONE) { tui_reset_hitboxes(&t); t.drag_kind = 0; } need_render = true; } else if (stream) stream_dirty = true;
        }
        if ((pfds[0].revents & (POLLHUP | POLLERR | POLLNVAL)) && !(pfds[0].revents & POLLIN)) { t.running = false; break; }
        if (pfds[0].revents & POLLIN) {
            if (inlen >= sizeof(inbuf)) memmove(inbuf, inbuf + 1, --inlen);
            ssize_t r = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen);
            if (r == 0 || (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) { t.running = false; break; }
            if (r > 0) {
                need_render = true; inlen += (size_t)r;
                if (inlen == 1 && inbuf[0] == 0x1b) {
                    struct pollfd sp = {STDIN_FILENO, POLLIN, 0};
                    if (poll(&sp, 1, 15) > 0) { ssize_t r2 = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen); if (r2 > 0) inlen += (size_t)r2; }
                }
                size_t pos = 0;
                while (pos < inlen) {
                    if (in_paste) {
                        const unsigned char *endp = (const unsigned char *)memmem(inbuf + pos, inlen - pos, "\x1b[201~", 6);
                        if (endp) {
                            size_t chunk = (size_t)(endp - (inbuf + pos));
                            if (paste_buf.len + chunk <= 262144) buf_push(&paste_buf, (const char *)(inbuf + pos), chunk);
                            pos = (size_t)(endp - inbuf) + 6; in_paste = false;
                            tui_handle_paste(&t, paste_buf.data ? paste_buf.data : "", paste_buf.len); buf_clear(&paste_buf); continue;
                        }
                        size_t tail = inlen - pos, keep = 0;
                        for (size_t k = 1; k <= 5 && k <= tail; k++) if (inbuf[inlen - k] == 0x1b && memcmp(inbuf + inlen - k, "\x1b[201~", k) == 0) { keep = k; break; }
                        size_t take = tail - keep;
                        if (take > 0 && paste_buf.len + take <= 262144) buf_push(&paste_buf, (const char *)(inbuf + pos), take);
                        pos = inlen - keep; break;
                    }
                    bool drop_ok = (t.modal.type == MODAL_NONE && t.focus == 0) || (t.modal.type == MODAL_PICKER && t.modal.dashboard && !t.modal.filter_focus);
                    if (pos == 0 && drop_ok && is_unbracketed_drop_chunk(inbuf, inlen) && tui_try_attach_image_paths(&t, (const char *)inbuf, inlen)) { pos = inlen; break; }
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
    buf_free(&paste_buf); term_leave(&t);
    sigaction(SIGWINCH, &old_w, NULL); sigaction(SIGTERM, &old_t, NULL); sigaction(SIGHUP, &old_h, NULL); sigaction(SIGINT, &old_i, NULL);
    __atomic_store_n(&t.running, false, __ATOMIC_RELEASE);
    tui_bg_chats_shutdown(&t);
    for (size_t fi = 0; fi < 5; fi++) sigaction(fsigs[fi], &old_f[fi], NULL);
    close(t.ev_pipe[0]); close(t.ev_pipe[1]); close(g_win_pipe[0]); close(g_win_pipe[1]); g_win_pipe[0] = g_win_pipe[1] = -1;
    pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
    for (size_t i = 0; i < t.n_evq; i++) { free(t.evq[i].kind); free(t.evq[i].text); free(t.evq[i].tool); }
    free(t.evq); tui_modal_clear(&t.modal); tui_entries_clear(&t); free(t.entries); free(t.spans); free(t.subagents);
    str_list_free(t.history, t.n_history); str_list_free(t.queue, t.n_queue);
    tui_drop_clear(&t); free(t.drop); tui_clear_imgs(&t);
    buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf); free(t.prev_cells); free(t.cur_cells);
    return 0;
}
