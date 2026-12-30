#include "bs_agent.h"

static void sanitize_oneline(const char *src, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0'; if (!src || !*src) return;
    size_t len = strlen(src), o = 0;
    for (size_t i = 0; i < len && o + 1 < cap; ) {
        unsigned char c = (unsigned char)src[i];
        if (c == '\n' || c == '\r' || c == '\t') { if (o > 0 && out[o - 1] != ' ') out[o++] = ' '; i++; }
        else if (c < 0x20 || (c == ' ' && o == 0)) i++;
        else { size_t nx = tui_utf8_next(src, len, i), cl = nx - i; if (o + cl >= cap) break; memcpy(out + o, src + i, cl); o += cl; i = nx; }
    }
    while (o > 0 && out[o - 1] == ' ') o--;
    out[o] = '\0';
}

#define SUB_LOG_CAP (MAX_TOOL_OUTPUT * 2)
static void sub_log_append_safe(SubagentView *sv, const char *s, size_t n) {
    if (!sv || !s || !n || sv->log.len >= SUB_LOG_CAP) return;
    size_t rem = SUB_LOG_CAP - sv->log.len;
    if (n <= rem) { tui_append_cell_safe(&sv->log, s, n); return; }
    size_t cut = bs_utf8_trunc_len(s, rem > 32 ? rem - 32 : 0);
    if (cut) tui_append_cell_safe(&sv->log, s, cut);
    buf_puts(&sv->log, "\n... [log truncated]\n");
}
static void log_ensure_nl(SubagentView *sv) {
    if (sv->log.len > 0 && sv->log.len < SUB_LOG_CAP && sv->log.data[sv->log.len - 1] != '\n') buf_push_c(&sv->log, '\n');
}

static void log_append_output_line(SubagentView *sv, const char *src) {
    if (!src || !*src || sv->log.len >= SUB_LOG_CAP) return;
    sub_log_append_safe(sv, src, strlen(src));
    log_ensure_nl(sv);
}

static void fmt_subagent_elapsed(const SubagentView *sv, char *out, size_t cap) {
    if (!sv->started_ms) { snprintf(out, cap, "saved"); return; }
    uint64_t end = sv->running ? now_ms() : (sv->finished_ms >= sv->started_ms ? sv->finished_ms : sv->started_ms);
    tui_fmt_dur(end - sv->started_ms, out, cap);
}

static int find_subagent_idx(const TuiState *t, const char *id) {
    if (!t || !id || !*id) return -1;
    for (size_t i = 0; i < t->n_subagents; i++) if (!strcmp(t->subagents[i].id, id)) return (int)i;
    return -1;
}

static Entry *find_entry_for_subagent(TuiState *t, int idx) {
    for (size_t i = 0; i < t->n_entries; i++) {
        if (t->entries[i].kind == ENT_SUBAGENT && t->entries[i].subagent_idx == idx) return &t->entries[i];
    }
    return NULL;
}

static SubagentView *alloc_subagent(TuiState *t, const char *id, int *out_idx) {
    if (t->n_subagents == t->cap_subagents) {
        t->cap_subagents = t->cap_subagents ? t->cap_subagents * 2 : 8;
        SubagentView *ns = (SubagentView *)realloc(t->subagents, t->cap_subagents * sizeof(SubagentView));
        if (!ns) abort();
        t->subagents = ns;
    }
    int idx = (int)t->n_subagents;
    SubagentView *sv = &t->subagents[t->n_subagents++];
    memset(sv, 0, sizeof(*sv));
    if (id && *id) snprintf(sv->id, sizeof(sv->id), "%s", id);
    else snprintf(sv->id, sizeof(sv->id), "subagent_%d", idx + 1);
    sv->index = (size_t)idx + 1; sv->total = t->n_subagents;
    sv->running = true; sv->ok = true; sv->started_ms = now_ms();
    buf_init(&sv->log);
    if (out_idx) *out_idx = idx;
    return sv;
}

static SubagentView *ensure_subagent(TuiState *t, const char *id, int *out_idx) {
    int idx = find_subagent_idx(t, id);
    if (idx >= 0) { if (out_idx) *out_idx = idx; return &t->subagents[idx]; }
    if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
    SubagentView *sv = alloc_subagent(t, id, &idx);
    Entry *e = tui_push_entry(t, ENT_SUBAGENT);
    e->subagent_idx = idx; e->running = true; e->ok = true;
    if (out_idx) *out_idx = idx;
    return sv;
}

void tui_subagents_clear(TuiState *t) {
    if (!t) return;
    for (size_t i = 0; i < t->n_subagents; i++) buf_free(&t->subagents[i].log);
    t->n_subagents = 0; t->active_subagent = -1; t->sub_scroll = 0; t->sub_max_scroll = 0; t->sub_follow = true;
    if (t->modal.type == MODAL_SUBAGENT) tui_modal_clear(&t->modal);
}

void tui_subagent_finish_active(TuiState *t) {
    if (!t) return;
    uint64_t now = now_ms();
    for (size_t i = 0; i < t->n_subagents; i++) {
        if (!t->subagents[i].running) continue;
        if (t->s && bs_agent_sub_is_active(t->s, t->subagents[i].id)) continue;
        t->subagents[i].running = false; t->subagents[i].has_finished = true; t->subagents[i].finished_ms = now;
        Entry *e = find_entry_for_subagent(t, (int)i);
        if (e) e->running = false;
    }
}

static void handle_subagent_start(TuiState *t, const UiEv *ev) {
    Arena a; arena_init(&a, 2048);
    Json *j = (ev->text && *ev->text) ? json_parse(&a, ev->text, strlen(ev->text), NULL, 0) : NULL;
    const char *jid = (j && j->kind == J_OBJ) ? json_str(j, "id", NULL) : NULL;
    const char *id = (ev->tool && *ev->tool) ? ev->tool : (jid && *jid ? jid : NULL);
    int64_t idx_v = (j && j->kind == J_OBJ) ? json_i64(j, "index", 0) : 0;
    int64_t tot_v = (j && j->kind == J_OBJ) ? json_i64(j, "total", 0) : 0;
    const char *task = (j && j->kind == J_OBJ) ? json_str(j, "task", json_str(j, "prompt", NULL)) : NULL;
    if (!task && (!j || j->kind != J_OBJ) && ev->text && *ev->text) task = ev->text;

    int sv_idx = find_subagent_idx(t, id);
    SubagentView *sv = sv_idx >= 0 ? &t->subagents[sv_idx] : NULL;
    if (!sv) {
        if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
        sv = alloc_subagent(t, id, &sv_idx);
        Entry *e = tui_push_entry(t, ENT_SUBAGENT);
        e->subagent_idx = sv_idx; e->running = true; e->ok = true;
    }
    if (idx_v > 0) sv->index = (size_t)idx_v;
    if (tot_v > 0) sv->total = (size_t)tot_v;
    else if (sv->total < t->n_subagents) sv->total = t->n_subagents;
    sv->running = true; sv->ok = true; sv->has_finished = false; sv->started_ms = now_ms();
    sanitize_oneline(task ? task : "", sv->task, sizeof(sv->task));
    snprintf(sv->current_action, sizeof(sv->current_action), "starting...");
    if (sv->log.len == 0) {
        buf_puts(&sv->log, "### Task\n");
        if (task && *task) { sub_log_append_safe(sv, task, strlen(task)); log_ensure_nl(sv); }
    }
    arena_free(&a);
}

static void append_stream_section(TuiState *t, const UiEv *ev, int sec, const char *hdr, const char *act) {
    if (!ev->text || !*ev->text) return;
    int sv_idx = -1;
    SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
    snprintf(sv->current_action, sizeof(sv->current_action), "%s", act);
    if (sv->log.len >= SUB_LOG_CAP) return;
    if (sv->stream_section != sec) {
        log_ensure_nl(sv);
        if (sv->log.len) buf_push_c(&sv->log, '\n');
        buf_printf(&sv->log, "### %s\n", hdr);
        sv->stream_section = sec;
    }
    sub_log_append_safe(sv, ev->text, strlen(ev->text));
}

static void handle_subagent_tool_start(TuiState *t, const UiEv *ev) {
    int sv_idx = -1;
    SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
    sv->tool_count++;
    Arena a; arena_init(&a, 2048);
    Json *j = (ev->text && *ev->text) ? json_parse(&a, ev->text, strlen(ev->text), NULL, 0) : NULL;
    const char *tname = (j && j->kind == J_OBJ) ? json_str(j, "name", "tool") : "tool";
    Buf ab; buf_init(&ab);
    if (j && j->kind == J_OBJ) {
        const Json *av = json_get(j, "args");
        if (!av) av = json_get(j, "arguments");
        if (av && av->kind == J_STR && av->u.str.s) buf_puts(&ab, av->u.str.s);
        else if (av) json_write(&ab, av);
    } else if (ev->text && *ev->text) buf_puts(&ab, ev->text);
    char sum[128] = "";
    if (ab.len) tui_format_tool_summary(ab.data, sum, sizeof(sum));
    snprintf(sv->current_action, sizeof(sv->current_action), "%s%s%s", tname, sum[0] ? " " : "", sum);
    log_ensure_nl(sv); sv->stream_section = 0;
    buf_printf(&sv->log, "\n> Tool: %s", tname);
    if (sum[0]) buf_printf(&sv->log, " (%s)", sum);
    buf_push_c(&sv->log, '\n');
    buf_free(&ab); arena_free(&a);
}

static void handle_subagent_tool_end(TuiState *t, const UiEv *ev) {
    int sv_idx = -1;
    SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
    Arena a; arena_init(&a, 2048);
    Json *j = (ev->text && *ev->text) ? json_parse(&a, ev->text, strlen(ev->text), NULL, 0) : NULL;
    const char *tname = (j && j->kind == J_OBJ) ? json_str(j, "name", "tool") : "tool";
    const char *outp = (j && j->kind == J_OBJ) ? json_str(j, "output", NULL) : NULL;
    if (!outp && (!j || j->kind != J_OBJ)) outp = ev->text;
    snprintf(sv->current_action, sizeof(sv->current_action), "%s %s", ev->ok ? "\xe2\x9c\x93" : "\xe2\x9c\x97", tname);
    log_ensure_nl(sv); sv->stream_section = 0;
    buf_printf(&sv->log, "%s %s:\n", ev->ok ? "\xe2\x9c\x93" : "\xe2\x9c\x97", tname);
    if (outp && *outp) log_append_output_line(sv, outp);
    arena_free(&a);
}

bool tui_subagent_handle_event(TuiState *t, const UiEv *ev) {
    if (!t || !ev || !ev->kind || strncmp(ev->kind, "subagent_", 9) != 0) return false;
    if (!strcmp(ev->kind, "subagent_start")) handle_subagent_start(t, ev);
    else if (!strcmp(ev->kind, "subagent_thinking")) append_stream_section(t, ev, 1, "Thinking", "thinking...");
    else if (!strcmp(ev->kind, "subagent_delta")) append_stream_section(t, ev, 2, "Output", "responding...");
    else if (!strcmp(ev->kind, "subagent_tool_start")) handle_subagent_tool_start(t, ev);
    else if (!strcmp(ev->kind, "subagent_tool_end")) handle_subagent_tool_end(t, ev);
    else if (!strcmp(ev->kind, "subagent_stats")) {
        int sv_idx = -1; SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
        if (ev->has_stats) { sv->decode_tok_s = ev->stats.decode_tok_s; sv->ttft_ms = ev->stats.ttft_ms; sv->has_stats = true; }
    } else if (!strcmp(ev->kind, "subagent_status")) {
        int sv_idx = -1;
        SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
        if (ev->text && *ev->text) {
            sanitize_oneline(ev->text, sv->current_action, sizeof(sv->current_action));
            if (sv->log.len < SUB_LOG_CAP) { log_ensure_nl(sv); sv->stream_section = 0; buf_puts(&sv->log, "[status] "); sub_log_append_safe(sv, ev->text, strlen(ev->text)); log_ensure_nl(sv); }
        }
    } else if (!strcmp(ev->kind, "subagent_end")) {
        int sv_idx = -1;
        SubagentView *sv = ensure_subagent(t, ev->tool, &sv_idx);
        sv->running = false; sv->ok = ev->ok; sv->has_finished = true; sv->has_result = true; sv->finished_ms = now_ms();
        if (ev->has_stats) { sv->decode_tok_s = ev->stats.decode_tok_s; sv->ttft_ms = ev->stats.ttft_ms; sv->has_stats = true; }
        Entry *e = find_entry_for_subagent(t, sv_idx);
        if (e) { e->running = false; e->ok = ev->ok; }
        if (ev->text && *ev->text) sanitize_oneline(ev->text, sv->current_action, sizeof(sv->current_action));
        else snprintf(sv->current_action, sizeof(sv->current_action), "%s", ev->ok ? "completed" : "failed");
        log_ensure_nl(sv); sv->stream_section = 0;
        buf_printf(&sv->log, "\n### Final Summary (%s)\n", ev->ok ? "DONE" : "ERROR");
        if (ev->text && *ev->text) log_append_output_line(sv, ev->text);
    }
    return true;
}

void tui_subagent_record_loaded(TuiState *t, const char *id, const char *name, const char *args_s) {
    if (!t) return;
    int sv_idx = -1;
    SubagentView *sv = alloc_subagent(t, id, &sv_idx);
    sv->running = false; sv->ok = true; sv->has_finished = true; sv->started_ms = sv->finished_ms = 0;
    Arena a; arena_init(&a, 2048);
    Json *j = (args_s && *args_s) ? json_parse(&a, args_s, strlen(args_s), NULL, 0) : NULL;
    const char *task = (j && j->kind == J_OBJ) ? json_str(j, "task", json_str(j, "prompt", NULL)) : NULL;
    if (!task) task = (args_s && *args_s) ? args_s : (name ? name : "subagent");
    sanitize_oneline(task, sv->task, sizeof(sv->task));
    snprintf(sv->current_action, sizeof(sv->current_action), "completed");
    buf_puts(&sv->log, "### Task\n");
    tui_append_cell_safe(&sv->log, task, strlen(task));
    log_ensure_nl(sv);
    arena_free(&a);
    Entry *e = tui_push_entry(t, ENT_SUBAGENT);
    e->subagent_idx = sv_idx; e->running = false; e->ok = true;
}

bool tui_subagent_apply_loaded_result(TuiState *t, const char *tool_call_id, const char *text, bool is_err) {
    if (!t || !t->n_subagents) return false;
    int idx = (tool_call_id && *tool_call_id) ? find_subagent_idx(t, tool_call_id) : -1;
    if (idx < 0 && t->n_entries && t->entries[t->n_entries - 1].kind == ENT_SUBAGENT) {
        int cand = t->entries[t->n_entries - 1].subagent_idx;
        if (cand >= 0 && (size_t)cand < t->n_subagents && !t->subagents[cand].has_result) idx = cand;
    }
    if (idx < 0 && (!tool_call_id || !*tool_call_id)) {
        for (size_t i = 0; i < t->n_subagents; i++) if (!t->subagents[i].has_result) { idx = (int)i; break; }
    }
    if (idx < 0) return false;
    if (text && strstr(text, "\"status\":\"running_in_background\"")) return true;
    SubagentView *sv = &t->subagents[idx];
    sv->has_result = true; sv->ok = !is_err;
    Entry *e = find_entry_for_subagent(t, idx);
    if (e) e->ok = !is_err;
    if (text && *text) sanitize_oneline(text, sv->current_action, sizeof(sv->current_action));
    else snprintf(sv->current_action, sizeof(sv->current_action), "%s", is_err ? "failed" : "completed");
    log_ensure_nl(sv);
    buf_printf(&sv->log, "\n### Final Summary (%s)\n", is_err ? "ERROR" : "DONE");
    if (text && *text) log_append_output_line(sv, text);
    return true;
}

void tui_subagent_open_modal(TuiState *t, int idx) {
    if (!t || t->n_subagents == 0) return;
    if (idx < 0 || (size_t)idx >= t->n_subagents) idx = (int)t->n_subagents - 1;
    tui_modal_clear(&t->modal);
    t->modal.type = MODAL_SUBAGENT;
    t->active_subagent = idx;
    t->sub_scroll = 0;
    t->sub_follow = true;
}

void tui_subagent_open_latest(TuiState *t) {
    if (!t || t->n_subagents == 0) return;
    int pick = (int)t->n_subagents - 1;
    for (size_t i = t->n_subagents; i > 0; i--) if (t->subagents[i - 1].running) { pick = (int)(i - 1); break; }
    tui_subagent_open_modal(t, pick);
}

void tui_subagent_switch(TuiState *t, int delta) {
    if (!t || t->n_subagents <= 1) return;
    int n = (int)t->n_subagents;
    t->active_subagent = (t->active_subagent + delta + n) % n;
    t->sub_scroll = 0;
    t->sub_follow = true;
}

static void push_card_header(TuiRLines *rl, const char *p1, int fg1, const char *p2, int fg2,
                             const char *p3, int fg3, int bg, bool hb) {
    tui_rlines_reserve(rl, 1);
    MdSpan *sp = (MdSpan *)calloc(3, sizeof(MdSpan));
    if (!sp) abort();
    sp[0] = (MdSpan){bs_strdup(p1), strlen(p1), fg1, bg, hb, true, false, false, false, 0};
    sp[1] = (MdSpan){bs_strdup(p2), strlen(p2), fg2, bg, hb, false, false, false, false, 0};
    sp[2] = (MdSpan){bs_strdup(p3), strlen(p3), fg3, bg, hb, true, false, false, false, 0};
    rl->lines[rl->len++] = (MdLine){sp, 3, 3, bg, hb};
}

void tui_render_subagent_card(const TuiState *t, const Entry *e, int w, int sbg, bool sel, TuiRLines *rl) {
    if (!t || !e || !rl || e->subagent_idx < 0 || (size_t)e->subagent_idx >= t->n_subagents) {
        tui_rlines_push_plain(rl, "Subagent (unavailable)", C_COMMENT, sbg, sel, false, false);
        return;
    }
    const SubagentView *sv = &t->subagents[e->subagent_idx];
    const char *icon = sv->running ? TUI_SPIN[t->tick % 10] : (sv->ok ? "\xe2\x9c\x93" : "\xe2\x9c\x97");
    const char *st_s = sv->running ? "running" : (sv->ok ? "done" : "error");
    int st_fg = sv->running ? C_TEAL : (sv->ok ? C_GREEN : C_RED);
    char el[24], left[96], tps[32] = "", mid[160];
    fmt_subagent_elapsed(sv, el, sizeof(el));
    if (sv->has_stats && sv->decode_tok_s > 0.0) snprintf(tps, sizeof(tps), " \xc2\xb7 %.0f tok/s", sv->decode_tok_s);
    snprintf(left, sizeof(left), "%s Subagent #%zu", icon, sv->index ? sv->index : (size_t)e->subagent_idx + 1);
    snprintf(mid, sizeof(mid), " \xc2\xb7 %s \xc2\xb7 %s \xc2\xb7 %zu tools%s", st_s, el, sv->tool_count, tps);
    const char *cta = "  [Open full screen ->]";
    size_t lc = tui_utf8_cols(left, strlen(left)), mc = tui_utf8_cols(mid, strlen(mid));
    if (w > 0 && (int)(lc + mc + strlen(cta)) > w) {
        cta = "  [View ->]";
        if ((int)(lc + mc + strlen(cta)) > w && tps[0]) snprintf(mid, sizeof(mid), " \xc2\xb7 %s \xc2\xb7 %s \xc2\xb7 %zu tools", st_s, el, sv->tool_count);
    }
    push_card_header(rl, left, st_fg, mid, C_FG_DARK, cta, C_CYAN, sbg, sel);
    tui_wrap_plain(rl, "  Task: ", "        ", sv->task[0] ? sv->task : "(no task)", w, C_FG, sbg, sel, false, false);
    if (sv->current_action[0]) {
        tui_wrap_plain(rl, "  \xe2\x94\x94 ", "    ", sv->current_action, w,
                       sv->running ? C_YELLOW : C_COMMENT, sbg, sel, false, false);
    }
}

static void flush_md_chunk(TuiRLines *rl, Buf *chunk, int w) {
    if (!chunk->len) return;
    MdLines ml = {0};
    md_render(chunk->data, w, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    if (ml.len > 0) {
        tui_rlines_reserve(rl, ml.len);
        memcpy(&rl->lines[rl->len], ml.lines, ml.len * sizeof(MdLine));
        rl->len += ml.len;
    }
    free(ml.lines); buf_clear(chunk);
}

static bool is_struct_hdr(const char *ln) {
    return !strcmp(ln, "### Task") || !strcmp(ln, "### Thinking") || !strcmp(ln, "### Output") ||
           !strcmp(ln, "### Final Summary (DONE)") || !strcmp(ln, "### Final Summary (ERROR)");
}

static void build_subagent_log_lines(const SubagentView *sv, int w, TuiRLines *rl) {
    if (!sv->log.data || !sv->log.len) return;
    Buf md, one; buf_init(&md); buf_init(&one);
    bool in_think = false, in_md = false;
    for (const char *p = sv->log.data; *p; ) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        buf_clear(&one); buf_push(&one, p, len);
        const char *ln = one.data ? one.data : "";
        if (is_struct_hdr(ln)) {
            flush_md_chunk(rl, &md, w);
            if (rl->len > 0) tui_rlines_push_plain(rl, "", C_FG, C_BG, false, false, false);
            tui_rlines_push_plain(rl, ln + 4, C_TEAL, C_BG, false, true, false);
            in_think = !strcmp(ln + 4, "Thinking");
            in_md = (!strcmp(ln + 4, "Output") || !strncmp(ln + 4, "Final Summary", 13));
        } else if (!in_md && !strncmp(ln, "> Tool: ", 8)) tui_wrap_plain(rl, "", "  ", ln, w, C_CYAN, C_BG, false, true, false);
        else if (!in_md && (!strncmp(ln, "\xe2\x9c\x93 ", 4) || !strncmp(ln, "\xe2\x9c\x97 ", 4))) tui_wrap_plain(rl, "", "  ", ln, w, !strncmp(ln, "\xe2\x9c\x93 ", 4) ? C_GREEN : C_RED, C_BG, false, false, false);
        else if (!in_md && !strncmp(ln, "[status] ", 9)) tui_wrap_plain(rl, "", "  ", ln, w, C_MAGENTA, C_BG, false, false, false);
        else if (in_md) { buf_puts(&md, ln); buf_push_c(&md, '\n'); }
        else if (!*ln) tui_rlines_push_plain(rl, "", C_FG, C_BG, false, false, false);
        else tui_wrap_plain(rl, "  ", "  ", ln, w, in_think ? C_DARK5 : C_FG, C_BG, false, false, in_think);
        p = nl ? nl + 1 : p + len;
    }
    buf_free(&one); flush_md_chunk(rl, &md, w); buf_free(&md);
}

void tui_render_subagent_modal(TuiState *t, Buf *b) {
    if (!t || !b || t->n_subagents == 0) { if (t) tui_modal_clear(&t->modal); return; }
    if (t->active_subagent < 0 || (size_t)t->active_subagent >= t->n_subagents) t->active_subagent = (int)t->n_subagents - 1;
    const SubagentView *sv = &t->subagents[t->active_subagent];
    int x = 1, y = 1, mw = t->cols, mh = t->rows, iw = mw - 4;
    if (mw < 20 || mh < 10) return;
    t->modal_x0 = x; t->modal_y0 = y; t->modal_x1 = x + mw - 1; t->modal_y1 = y + mh - 1;
    tui_draw_box_titled(b, x, y, mw, mh, C_TEAL, -1, NULL, C_TEAL);

    int hy = y + 1, bx = x + 2, back_len = 11;
    tui_b_mv(b, hy, bx); tui_b_fg(b, C_BG); tui_b_bg(b, C_TEAL);
    buf_puts(b, "\x1b[1m[ <- Back ]"); tui_b_rst(b);
    t->sub_back_y = hy; t->sub_back_x0 = bx; t->sub_back_x1 = bx + back_len - 1;

    if (t->n_subagents > 1) {
        int nx = x + mw - 23;
        if (nx > bx + back_len + 4) {
            t->sub_nav_y = hy;
            t->sub_prev_x0 = nx; t->sub_prev_x1 = nx + 9;
            t->sub_next_x0 = nx + 11; t->sub_next_x1 = nx + 20;
            tui_b_mv(b, hy, nx); tui_b_fg(b, C_TEAL); tui_b_bg(b, C_BG_HL);
            buf_puts(b, "\x1b[1m[ < Prev ]"); tui_b_rst(b); buf_push_c(b, ' ');
            tui_b_fg(b, C_TEAL); tui_b_bg(b, C_BG_HL);
            buf_puts(b, "\x1b[1m[ Next > ]"); tui_b_rst(b);
        }
    }

    int mid_x = bx + back_len + 2, mid_end = (t->sub_nav_y > 0) ? t->sub_prev_x0 - 2 : x + mw - 2, mid_w = mid_end - mid_x;
    if (mid_w > 4) {
        char el[24], pf[64] = "", hdr[224];
        fmt_subagent_elapsed(sv, el, sizeof(el));
        if (sv->has_stats && sv->decode_tok_s > 0.0) snprintf(pf, sizeof(pf), " \xc2\xb7 %.0f tok/s", sv->decode_tok_s);
        size_t total_m = t->n_subagents > sv->total ? t->n_subagents : (sv->total ? sv->total : t->n_subagents);
        snprintf(hdr, sizeof(hdr), "Subagent #%zu of %zu \xc2\xb7 %s \xc2\xb7 %s \xc2\xb7 %zu tools%s",
                 sv->index ? sv->index : (size_t)t->active_subagent + 1, total_m,
                 sv->running ? "RUNNING" : (sv->ok ? "DONE" : "ERROR"), el, sv->tool_count, pf);
        tui_b_line(b, hy, mid_x, sv->running ? C_TEAL : (sv->ok ? C_GREEN : C_RED), true, hdr, mid_w);
    }

    TuiRLines tl = {0};
    tui_wrap_plain(&tl, "Task: ", "      ", sv->task[0] ? sv->task : "(no task)", iw, C_FG_DARK, C_BG, false, false, false);
    int r = y + 2, max_tr = (mh >= 14) ? 2 : 1;
    for (int i = 0; i < max_tr && (size_t)i < tl.len; i++) tui_render_md_line(b, r++, x + 2, iw, &tl.lines[i]);
    tui_rlines_free(&tl);

    tui_b_mv(b, r, x); tui_b_fg(b, C_TEAL); buf_puts(b, "\xe2\x94\x9c");
    for (int c = 1; c < mw - 1; c++) buf_puts(b, "\xe2\x94\x80");
    buf_puts(b, "\xe2\x94\xa4"); tui_b_rst(b); r++;

    int body_y0 = r, body_h = (y + mh - 3) - body_y0 + 1;
    if (body_h >= 1) {
        TuiRLines bl = {0};
        build_subagent_log_lines(sv, iw, &bl);
        size_t max_sc = bl.len > (size_t)body_h ? bl.len - (size_t)body_h : 0;
        t->sub_max_scroll = max_sc;
        if (sv->running && t->sub_follow) t->sub_scroll = max_sc;
        else if (t->sub_scroll > max_sc) t->sub_scroll = max_sc;
        if (bl.len == 0) tui_b_line(b, body_y0, x + 2, C_COMMENT, false, "Waiting for subagent output...", iw);
        else for (int i = 0; i < body_h && t->sub_scroll + (size_t)i < bl.len; i++)
            tui_render_md_line(b, body_y0 + i, x + 2, iw, &bl.lines[t->sub_scroll + (size_t)i]);
        tui_rlines_free(&bl);
    }
    tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false,
               "Esc/q: back \xc2\xb7 \xe2\x86\x91\xe2\x86\x93/wheel: scroll \xc2\xb7 \xe2\x86\x90\xe2\x86\x92/Tab: switch", iw);
}

bool tui_subagent_handle_click(TuiState *t, int mx, int my) {
    if (!t || t->modal.type != MODAL_SUBAGENT) return false;
    if (t->sub_back_y > 0 && my == t->sub_back_y && mx >= t->sub_back_x0 && mx <= t->sub_back_x1) {
        tui_modal_clear(&t->modal);
        return true;
    }
    if (t->n_subagents > 1 && t->sub_nav_y > 0 && my == t->sub_nav_y) {
        if (mx >= t->sub_prev_x0 && mx <= t->sub_prev_x1) tui_subagent_switch(t, -1);
        else if (mx >= t->sub_next_x0 && mx <= t->sub_next_x1) tui_subagent_switch(t, 1);
    }
    return true;
}

static void sub_scroll_move(TuiState *t, ssize_t delta) {
    if (delta < 0) {
        size_t s = (size_t)(-delta);
        t->sub_scroll = t->sub_scroll > s ? t->sub_scroll - s : 0;
        t->sub_follow = false;
    } else {
        size_t s = (size_t)delta;
        t->sub_scroll = (t->sub_scroll + s < t->sub_max_scroll) ? t->sub_scroll + s : t->sub_max_scroll;
        if (t->sub_scroll >= t->sub_max_scroll) t->sub_follow = true;
    }
}

void tui_subagent_handle_key(TuiState *t, const KeyEv *k) {
    if (!t || !k) return;
    ssize_t page = (ssize_t)(t->rows > 8 ? t->rows - 7 : 4);
    char c = (k->code == K_CHAR && k->ch_len == 1) ? k->ch[0] : 0;
    if (k->code == K_ESC || k->code == K_BS || c == 'q') tui_modal_clear(&t->modal);
    else if (k->code == K_LEFT || k->code == K_STAB) tui_subagent_switch(t, -1);
    else if (k->code == K_RIGHT || k->code == K_TAB) tui_subagent_switch(t, 1);
    else if (k->code == K_UP || k->code == K_MW_UP || c == 'k') sub_scroll_move(t, k->code == K_MW_UP ? -3 : -1);
    else if (k->code == K_DOWN || k->code == K_MW_DN || c == 'j') sub_scroll_move(t, k->code == K_MW_DN ? 3 : 1);
    else if (k->code == K_PGUP || k->code == K_CTRL_U) sub_scroll_move(t, -page);
    else if (k->code == K_PGDN || k->code == K_CTRL_D) sub_scroll_move(t, page);
    else if (k->code == K_HOME || k->code == K_DOC_START || c == 'g') { t->sub_scroll = 0; t->sub_follow = false; }
    else if (k->code == K_END || k->code == K_DOC_END || c == 'G') { t->sub_scroll = t->sub_max_scroll; t->sub_follow = true; }
}
