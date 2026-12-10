#include "tui_internal.h"

static void append_json_text(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    if (c->kind != J_ARR) return;
    for (size_t i = 0; i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i];
        const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "text") || !strcmp(ct, "input_text") || !strcmp(ct, "output_text")) {
            const char *tx = json_str(it, "text", NULL);
            if (tx && *tx) buf_puts(out, tx);
        }
    }
}

static void push_loaded_tool(TuiState *t, const char *id, const char *name, const char *args_s) {
    const char *nm = (name && *name) ? name : "tool";
    if (!strcmp(nm, "subagent") || !strncmp(nm, "subagent_", 9)) {
        tui_subagent_record_loaded(t, id, nm, args_s);
        return;
    }
    Entry *te = tui_push_entry(t, ENT_TOOL);
    snprintf(te->name, sizeof(te->name), "%s", nm);
    if (args_s && *args_s) tui_format_tool_summary(args_s, te->summary, sizeof(te->summary));
    te->ok = true; te->running = false;
}

static void push_loaded_asst(TuiState *t, const Json *c, const Json *tcs, const char *rc_str) {
    Buf th; buf_init(&th);
    if (c && c->kind == J_ARR) {
        for (size_t i = 0; i < c->u.arr.len; i++) {
            const Json *it = c->u.arr.items[i];
            if (!strcmp(json_str(it, "type", ""), "thinking")) {
                const char *s = json_str(it, "thinking", NULL);
                if (!s || !*s) s = json_str(it, "text", NULL);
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
            const Json *it = c->u.arr.items[i];
            const char *ct = json_str(it, "type", "");
            if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
                const char *nm = json_str(it, "name", json_str(it, "toolName", "tool"));
                const char *id = json_str(it, "id", json_str(it, "toolCallId", ""));
                const Json *av = json_get(it, "arguments");
                if (!av) av = json_get(it, "input");
                Buf ab; buf_init(&ab);
                if (av && av->kind == J_STR && av->u.str.s) buf_puts(&ab, av->u.str.s);
                else if (av) json_write(&ab, av);
                push_loaded_tool(t, id, nm, ab.data); buf_free(&ab); pushed_tool = true;
            }
        }
    }
    if (!pushed_tool && tcs && tcs->kind == J_ARR) {
        for (size_t i = 0; i < tcs->u.arr.len; i++) {
            const Json *tc = tcs->u.arr.items[i], *fn = json_get(tc, "function");
            const char *nm = fn ? json_str(fn, "name", "tool") : json_str(tc, "name", "tool");
            const char *id = json_str(tc, "id", "");
            const char *as = fn ? json_str(fn, "arguments", "") : json_str(tc, "arguments", "");
            push_loaded_tool(t, id, nm, as);
        }
    }
}

static void push_loaded_tool_result(TuiState *t, const char *tcid, const Json *c, bool is_err) {
    Buf tb; buf_init(&tb); append_json_text(c, &tb);
    if (tui_subagent_apply_loaded_result(t, tcid, tb.data ? tb.data : "", is_err)) {
        buf_free(&tb);
        return;
    }
    if (tb.len) {
        Entry *te = (t->n_entries && t->entries[t->n_entries - 1].kind == ENT_TOOL && t->entries[t->n_entries - 1].text.len == 0)
            ? &t->entries[t->n_entries - 1] : tui_push_entry(t, ENT_TOOL);
        if (!te->name[0]) snprintf(te->name, sizeof(te->name), "tool");
        te->running = false; te->ok = !is_err;
        if (tb.len > MAX_TOOL_OUTPUT) {
            tui_append_cell_safe(&te->text, tb.data, MAX_TOOL_OUTPUT);
            buf_printf(&te->text, "\n... [truncated %zu bytes]", tb.len - MAX_TOOL_OUTPUT);
        } else tui_append_cell_safe(&te->text, tb.data, tb.len);
    }
    buf_free(&tb);
}

static void queue_clear_mem(TuiState *t) {
    str_list_free(t->queue, t->n_queue);
    t->queue = NULL;
    t->n_queue = 0;
    t->editing_queue_idx = -1;
}

void tui_queue_persist(TuiState *t) {
    if (!t || !t->s || t->s->no_session || !t->s->session_file[0]) return;
    Buf ev; buf_init(&ev);
    buf_puts(&ev, "{\"items\":[");
    for (size_t i = 0; i < t->n_queue; i++) {
        if (i) buf_push_c(&ev, ',');
        buf_push_c(&ev, '"');
        const char *s = t->queue[i] ? t->queue[i] : "";
        json_escape_append(&ev, s, strlen(s));
        buf_push_c(&ev, '"');
    }
    buf_puts(&ev, "]}");
    session_append_event(t->s->session_file, ++t->s->seq, "session/queue", ev.data);
    buf_free(&ev);
}

static void restore_queue_from_json(TuiState *t, const Json *items) {
    queue_clear_mem(t);
    if (!items || items->kind != J_ARR) return;
    for (size_t i = 0; i < items->u.arr.len; i++) {
        const Json *it = items->u.arr.items[i];
        if (it && it->kind == J_STR && it->u.str.s && it->u.str.s[0]) {
            char **nq = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *));
            if (!nq) break;
            t->queue = nq;
            t->queue[t->n_queue++] = bs_strdup(it->u.str.s);
        }
    }
}

int tui_load_entry_cb(const char *line, size_t len, void *ctx) {
    TuiState *t = (TuiState *)ctx;
    Arena a; arena_init(&a, 2048);
    Json *ev = json_parse(&a, line, len, NULL, 0);
    if (ev && ev->kind == J_OBJ) {
        const char *tp = json_str(ev, "type", "");
        const Json *d = json_get(ev, "data");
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
            const char *rc = msg ? json_str(msg, "reasoning_content", NULL) : NULL;
            if (!rc) rc = json_str(d, "reasoning_content", NULL);
            push_loaded_asst(t, msg ? json_get(msg, "content") : json_get(d, "content"),
                             msg ? json_get(msg, "tool_calls") : json_get(d, "tool_calls"), rc);
        } else if (!strcmp(tp, "tool/result") && d) {
            const Json *msg = json_get(d, "message");
            const char *tcid = json_str(msg ? msg : d, "toolCallId", json_str(msg ? msg : d, "tool_call_id", NULL));
            push_loaded_tool_result(t, tcid, msg ? json_get(msg, "content") : json_get(d, "content"), json_bool(msg ? msg : d, "isError", false));
        } else if (!strcmp(tp, "turn/end") && d) {
            const Json *rsn = json_get(d, "reason");
            const char *kind = json_str(rsn, "kind", "completed");
            if (strcmp(kind, "completed") != 0) {
                const char *emsg = json_str(rsn, "message", NULL);
                const char *ecode = json_str(rsn, "code", NULL);
                int64_t tn = json_i64(d, "turn", 0);
                char fb[256];
                if (emsg && *emsg) tui_add_notice(t, emsg, 2);
                else if (ecode && *ecode) { snprintf(fb, sizeof(fb), "Turn %lld error: %s", (long long)tn, ecode); tui_add_notice(t, fb, 2); }
                else if (tn > 0) { snprintf(fb, sizeof(fb), "Turn %lld ended with an error", (long long)tn); tui_add_notice(t, fb, 2); }
                else tui_add_notice(t, "Turn ended with an error", 2);
            }
        } else if (!strcmp(tp, "turn/error") && d) {
            const char *emsg = json_str(d, "message", json_str(d, "error", "Turn ended with an error"));
            tui_add_notice(t, emsg, 2);
        } else if (!strcmp(tp, "session/queue") && d) {
            restore_queue_from_json(t, json_get(d, "items"));
        } else if (!*tp) {
            const char *role = json_str(ev, "role", "");
            const Json *c = json_get(ev, "content");
            if (!strcmp(role, "user") && c) {
                Buf tb; buf_init(&tb); append_json_text(c, &tb);
                if (tb.len) { Entry *e = tui_push_entry(t, ENT_USER); tui_append_cell_safe(&e->text, tb.data, tb.len); }
                buf_free(&tb);
            } else if (!strcmp(role, "assistant")) {
                push_loaded_asst(t, c, json_get(ev, "tool_calls"), json_str(ev, "reasoning_content", NULL));
            } else if (!strcmp(role, "tool") && c) {
                const char *tcid = json_str(ev, "toolCallId", json_str(ev, "tool_call_id", NULL));
                push_loaded_tool_result(t, tcid, c, json_bool(ev, "isError", false));
            }
        }
    }
    arena_free(&a);
    return 0;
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
    char *txt = bs_strdup(t->queue[idx]);
    tui_queue_remove(t, idx);
    buf_clear(&t->prompt);
    if (txt) { buf_puts(&t->prompt, txt); free(txt); }
    t->cursor = t->prompt.len; t->prompt_scroll = 0; t->desired_col = -1; t->hist_idx = -1;
    t->editing_queue_idx = (int64_t)idx; t->focus = 0;
    tui_rebuild_dropdown(t);
    tui_set_toast(t, "editing queued prompt (Enter re-queues in place)");
}

void tui_cancel_queued(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return;
    free(t->queue[idx]);
    if (idx + 1 < t->n_queue) memmove(&t->queue[idx], &t->queue[idx + 1], (t->n_queue - idx - 1) * sizeof(char *));
    t->n_queue--;
    if (t->n_queue == 0) { free(t->queue); t->queue = NULL; }
    if (t->editing_queue_idx >= 0) {
        if ((int64_t)idx < t->editing_queue_idx) t->editing_queue_idx--;
        if (t->editing_queue_idx > (int64_t)t->n_queue) t->editing_queue_idx = (int64_t)t->n_queue;
    }
    tui_queue_persist(t);
    tui_set_toast(t, "cancelled queued prompt");
}
