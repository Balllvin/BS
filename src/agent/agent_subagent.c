#include "bs_agent.h"

typedef struct SubBatch SubBatch;

typedef struct {
    SubBatch *batch;
    char tc_id[96];
    char *prompt;
    char *role_model;
    char *role_eff;
    char task_summary[200];
    bool valid;
    int rc;
    Buf out;
    bool any_declined;
    uint64_t total_in;
    uint64_t total_out;
} SubItem;

struct SubBatch {
    AgentSession *parent;
    SubItem *items;
    size_t n_items;
    size_t next_idx;
    pthread_mutex_t mu;
    pthread_mutex_t approve_mu;
};

static pthread_mutex_t g_sub_seq_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_sub_seq = 0;

static size_t utf8_trunc_len(const char *s, size_t max_bytes) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (n <= max_bytes) return n;
    n = max_bytes;
    while (n > 0 && ((unsigned char)s[n] & 0xC0U) == 0x80U) n--;
    return n;
}

static void build_task_summary(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    dst[0] = '\0';
    if (!src || !*src) return;
    size_t i = 0, w = 0;
    bool prev_ws = true;
    size_t max_w = cap > 4 ? cap - 4 : cap - 1;
    while (src[i] && w < max_w) {
        unsigned char c = (unsigned char)src[i++];
        if (c == '\n' || c == '\r' || c == '\t' || c == ' ') {
            if (!prev_ws) { dst[w++] = ' '; prev_ws = true; }
        } else {
            dst[w++] = (char)c;
            prev_ws = false;
        }
    }
    if (src[i] && ((unsigned char)src[i] & 0xC0U) == 0x80U) {
        while (w > 0 && ((unsigned char)dst[w - 1] & 0xC0U) == 0x80U) w--;
        if (w > 0 && ((unsigned char)dst[w - 1] & 0xC0U) == 0xC0U) w--;
    }
    while (w > 0 && dst[w - 1] == ' ') w--;
    while (src[i] == '\n' || src[i] == '\r' || src[i] == '\t' || src[i] == ' ') i++;
    dst[w] = '\0';
    if (src[i] && w + 4 <= cap) memcpy(dst + w, "...", 4);
}

static void assign_unique_tc_id(const SubItem *prev, size_t count, const char *raw_id,
                                 size_t index1, char *out, size_t cap) {
    char base[80];
    if (raw_id && *raw_id) snprintf(base, sizeof(base), "%s", raw_id);
    else snprintf(base, sizeof(base), "sub_%zu", index1);
    snprintf(out, cap, "%s", base);
    for (size_t suffix = index1; ; suffix++) {
        bool dup = false;
        for (size_t k = 0; k < count; k++) {
            if (!strcmp(prev[k].tc_id, out)) { dup = true; break; }
        }
        if (!dup) break;
        snprintf(out, cap, "%s_%zu", base, suffix);
    }
}

static ApprovalDecision subagent_approve_cb(const ApprovalRequest *req, void *ctx) {
    SubBatch *b = (SubBatch *)ctx;
    if (!b || !b->parent || !b->parent->tctx.approve_cb) return APPROVE_DENY;
    pthread_mutex_lock(&b->approve_mu);
    ApprovalDecision d = b->parent->tctx.approve_cb(req, b->parent->tctx.approve_ctx);
    pthread_mutex_unlock(&b->approve_mu);
    return d;
}

static void subagent_relay_cb(const AgentUiEvent *ev, void *vctx) {
    SubItem *it = (SubItem *)vctx;
    if (!ev || !ev->kind || !it || !it->batch || !it->batch->parent || !it->batch->parent->ev_cb) return;
    SubBatch *b = it->batch;
    const char *rkind = NULL;
    const char *rtext = ev->text ? ev->text : "";
    bool rok = ev->ok;
    Buf jb; buf_init(&jb);
    bool use_jb = false;

    if (!strcmp(ev->kind, "thinking")) {
        rkind = "subagent_thinking";
        rok = true;
    } else if (!strcmp(ev->kind, "delta")) {
        rkind = "subagent_delta";
        rok = true;
    } else if (!strcmp(ev->kind, "tool_start")) {
        rkind = "subagent_tool_start";
        rok = true;
        use_jb = true;
        buf_puts(&jb, "{\"name\":");
        bs_agent_jstr_q(&jb, ev->tool ? ev->tool : "", ev->tool ? strlen(ev->tool) : 0);
        buf_puts(&jb, ",\"args\":");
        bs_agent_jstr_q(&jb, rtext, strlen(rtext));
        buf_push_c(&jb, '}');
    } else if (!strcmp(ev->kind, "tool_end")) {
        rkind = "subagent_tool_end";
        use_jb = true;
        size_t trunc = utf8_trunc_len(rtext, 512);
        buf_puts(&jb, "{\"name\":");
        bs_agent_jstr_q(&jb, ev->tool ? ev->tool : "", ev->tool ? strlen(ev->tool) : 0);
        buf_puts(&jb, ",\"output\":");
        bs_agent_jstr_q(&jb, rtext, trunc);
        buf_push_c(&jb, '}');
    } else if (!strcmp(ev->kind, "status") || !strcmp(ev->kind, "error")) {
        rkind = "subagent_status";
        if (!strcmp(ev->kind, "error")) rok = false;
    } else {
        buf_free(&jb);
        return;
    }

    pthread_mutex_lock(&b->mu);
    bs_agent_emit_ev(b->parent, rkind, use_jb ? jb.data : rtext, it->tc_id, NULL, rok);
    pthread_mutex_unlock(&b->mu);
    buf_free(&jb);
}

static void run_subagent_item(SubBatch *b, SubItem *it) {
    if (!it->valid) return;
    AgentSession *s = b->parent;
    AgentSession child;
    if (bs_agent_start_inner(&child, &s->cfg, s->tctx.cwd, NULL, false, false,
                             s->tctx.subagent_depth + 1, s->session_id, &s->tctx.hidden,
                             s->tctx.mcp_clients, s->tctx.n_mcp_clients,
                             s->tctx.mcp_tools, s->tctx.n_mcp_tools) != 0) {
        buf_puts(&it->out, "subagent error: failed to start child session");
        it->rc = -1;
        return;
    }
    child.tctx.mode = s->tctx.mode;
    child.tctx.sandbox = s->tctx.sandbox;
    child.tctx.allow_net = s->tctx.allow_net;
    if (s->tctx.approve_cb) {
        child.tctx.approve_cb = subagent_approve_cb;
        child.tctx.approve_ctx = b;
    }
    child.tctx.cancel_flag = s->tctx.cancel_flag;
    child.disable_web_search = s->disable_web_search;
    child.ev_cb = subagent_relay_cb;
    child.ev_ctx = it;

    if (it->role_model && *it->role_model) {
        split_model_target(it->role_model, s->provider, child.provider, sizeof(child.provider),
                           child.model, sizeof(child.model));
        agent_refresh_route(&child);
    } else if (s->cfg.subagent_model && *s->cfg.subagent_model &&
               s->cfg.subagent_model_mode && !strcmp(s->cfg.subagent_model_mode, "fixed")) {
        split_model_target(s->cfg.subagent_model, s->provider, child.provider, sizeof(child.provider),
                           child.model, sizeof(child.model));
        agent_refresh_route(&child);
    }
    if (it->role_eff && *it->role_eff) {
        snprintf(child.effort, sizeof(child.effort), "%s", it->role_eff);
    } else if (s->cfg.subagent_effort && *s->cfg.subagent_effort &&
               s->cfg.subagent_effort_mode && !strcmp(s->cfg.subagent_effort_mode, "fixed")) {
        snprintf(child.effort, sizeof(child.effort), "%s", s->cfg.subagent_effort);
    }

    LlmErrorCode ec = LLM_OK;
    it->rc = agent_run_turn(&child, it->prompt, NULL, 0, &it->out, &ec);
    if (it->rc != 0 && it->out.len == 0) {
        buf_printf(&it->out, "subagent error: %s", llm_error_code_str(ec));
    }
    it->any_declined = child.any_declined;
    it->total_in = child.total_in;
    it->total_out = child.total_out;
    agent_shutdown(&child);
}

static void *subagent_worker(void *vctx) {
    SubBatch *b = (SubBatch *)vctx;
    for (;;) {
        SubItem *it = NULL;
        pthread_mutex_lock(&b->mu);
        while (b->next_idx < b->n_items) {
            SubItem *cand = &b->items[b->next_idx++];
            if (cand->valid) { it = cand; break; }
        }
        pthread_mutex_unlock(&b->mu);
        if (!it) break;
        run_subagent_item(b, it);
    }
    return NULL;
}

static size_t subagent_worker_cap(const AgentSession *s, size_t n_valid) {
    size_t cap = 4;
    if (s->cfg.max_agents >= 2) cap = s->cfg.max_agents;
    if (s->cfg.max_subagents > 0 && s->cfg.max_subagents < cap) cap = s->cfg.max_subagents;
    if (cap < 1) cap = 1;
    if (cap > n_valid) cap = n_valid;
    return cap;
}

void bs_agent_run_subagent_batch(AgentSession *s, SubagentCallReq *reqs, size_t n) {
    if (!s || !reqs || n == 0) return;
    SubItem *items = (SubItem *)calloc(n, sizeof(SubItem));
    if (!items) abort();

    SubBatch batch = {
        .parent = s,
        .items = items,
        .n_items = n,
        .next_idx = 0
    };
    pthread_mutex_init(&batch.mu, NULL);
    pthread_mutex_init(&batch.approve_mu, NULL);

    size_t n_valid = 0;
    for (size_t i = 0; i < n; i++) {
        SubItem *it = &items[i];
        it->batch = &batch;
        buf_init(&it->out);
        assign_unique_tc_id(items, i, reqs[i].tc_id, i + 1, it->tc_id, sizeof(it->tc_id));

        const char *aj = (reqs[i].args_json && *reqs[i].args_json) ? reqs[i].args_json : "{}";
        Arena a; arena_init(&a, 2048);
        Json *args = json_parse(&a, aj, strlen(aj), NULL, 0);
        const char *prompt = json_str(args, "prompt", json_str(args, "task", ""));
        const char *task = json_str(args, "task", NULL);
        const char *rm = json_str(args, "model", NULL);
        const char *re = json_str(args, "effort", NULL);
        build_task_summary((task && *task) ? task : prompt, it->task_summary, sizeof(it->task_summary));
        if (prompt && *prompt) {
            it->prompt = bs_strdup(prompt);
            it->role_model = (rm && *rm) ? bs_strdup(rm) : NULL;
            it->role_eff = (re && *re) ? bs_strdup(re) : NULL;
            it->valid = true;
            n_valid++;
        } else {
            it->valid = false;
            it->rc = -1;
            buf_puts(&it->out, "subagent error: missing prompt");
        }
        arena_free(&a);
    }

    for (size_t i = 0; i < n; i++) {
        Buf jb; buf_init(&jb);
        buf_puts(&jb, "{\"id\":");
        bs_agent_jstr_q(&jb, items[i].tc_id, strlen(items[i].tc_id));
        buf_printf(&jb, ",\"index\":%zu,\"total\":%zu,\"task\":", i + 1, n);
        bs_agent_jstr_q(&jb, items[i].task_summary, strlen(items[i].task_summary));
        buf_push_c(&jb, '}');
        bs_agent_emit_ev(s, "subagent_start", jb.data, items[i].tc_id, NULL, true);
        buf_free(&jb);
    }

    size_t n_workers = (n_valid >= 2) ? subagent_worker_cap(s, n_valid) : 1;
    if (n_valid == 1 || n_workers <= 1) {
        for (size_t i = 0; i < n; i++) {
            if (items[i].valid) run_subagent_item(&batch, &items[i]);
        }
    } else if (n_valid >= 2) {
        pthread_t *ths = (pthread_t *)calloc(n_workers, sizeof(pthread_t));
        size_t spawned = 0;
        if (ths) {
            for (size_t w = 0; w < n_workers; w++) {
                if (pthread_create(&ths[spawned], NULL, subagent_worker, &batch) == 0) spawned++;
            }
        }
        if (spawned == 0) subagent_worker(&batch);
        else for (size_t w = 0; w < spawned; w++) pthread_join(ths[w], NULL);
        free(ths);
    }

    for (size_t i = 0; i < n; i++) {
        if (items[i].any_declined) s->any_declined = true;
        s->total_in += items[i].total_in;
        s->total_out += items[i].total_out;
        const char *end_txt = items[i].out.len ? items[i].out.data
                                               : (items[i].rc == 0 ? "" : "subagent failed");
        bs_agent_emit_ev(s, "subagent_end", end_txt, items[i].tc_id, NULL, items[i].rc == 0);
        reqs[i].rc = items[i].rc;
        buf_clear(&reqs[i].out);
        if (items[i].out.len) buf_push(&reqs[i].out, items[i].out.data, items[i].out.len);
        buf_free(&items[i].out);
        free(items[i].prompt);
        free(items[i].role_model);
        free(items[i].role_eff);
    }

    pthread_mutex_destroy(&batch.approve_mu);
    pthread_mutex_destroy(&batch.mu);
    free(items);
}

int bs_agent_run_subagent_one(AgentSession *s, const char *tc_id, const char *args_json, Buf *out) {
    if (!s || !out) return -1;
    char auto_id[32];
    const char *eff_id = tc_id;
    if (!eff_id || !*eff_id) {
        pthread_mutex_lock(&g_sub_seq_mu);
        uint64_t seq = ++g_sub_seq;
        pthread_mutex_unlock(&g_sub_seq_mu);
        snprintf(auto_id, sizeof(auto_id), "sub_%llu", (unsigned long long)seq);
        eff_id = auto_id;
    }
    SubagentCallReq req = {
        .tc_id = eff_id,
        .args_json = args_json ? args_json : "{}",
        .rc = 0
    };
    buf_init(&req.out);
    bs_agent_run_subagent_batch(s, &req, 1);
    buf_clear(out);
    if (req.out.len) buf_push(out, req.out.data, req.out.len);
    int rc = req.rc;
    buf_free(&req.out);
    return rc;
}

static int resolve_session_ref(const char *id, const char *cwd, SessionMeta *out) {
    if (!id || !*id || strcmp(id, "last") == 0) return session_find("last", cwd, out);
    return (session_find(id, cwd, out) == 0 || (cwd && session_find(id, NULL, out) == 0)) ? 0 : -1;
}

typedef struct { Arena *a; Json *header, *events; } ExportCollect;
static int collect_events_cb(const char *line, size_t len, void *vctx) {
    ExportCollect *ec = (ExportCollect *)vctx; Json *val = json_parse(ec->a, line, len, NULL, 0);
    if (!val || val->kind != J_OBJ) return 0;
    if (!ec->header && ec->events->u.arr.len == 0 && !strcmp(json_str(val, "type", ""), "session")) ec->header = val;
    else json_arr_push(ec->a, ec->events, val);
    return 0;
}

int session_export(const char *id, const char *cwd, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;
    Arena a; arena_init(&a, 16384); ExportCollect ec = { &a, NULL, json_new_arr(&a) };
    if (session_stream_events(meta.file, collect_events_cb, &ec) < 0) { arena_free(&a); return -1; }
    if (!ec.header) ec.header = json_new_obj(&a);
    if (as_json) {
        Json *root = json_new_obj(&a); json_obj_set(&a, root, "header", ec.header); json_obj_set(&a, root, "events", ec.events);
        json_write(out, root); buf_push_c(out, '\n'); arena_free(&a); return 0;
    }
    char started[64] = ""; const Json *cv = json_get(ec.header, "createdAt"), *last_queue = NULL;
    if (cv && cv->kind == J_NUM) { time_t sec = (time_t)(cv->u.num / 1000.0); struct tm ltm; if (localtime_r(&sec, &ltm)) strftime(started, sizeof(started), "%Y-%m-%d %H:%M:%S %Z", &ltm); }
    else if (cv && cv->kind == J_STR && cv->u.str.s) snprintf(started, sizeof(started), "%s", cv->u.str.s);
    buf_printf(out, "# %s\n\n- session: %s\n- cwd: %s\n- started: %s\n\n", meta.title, meta.id, meta.cwd, started);
    Buf tmp; buf_init(&tmp);
    for (size_t i = 0; i < ec.events->u.arr.len; i++) {
        const Json *ev = ec.events->u.arr.items[i], *d = json_get(ev, "data"); const char *tp = json_str(ev, "type", "");
        if (!d) continue;
        if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(d, "source"), "kind", ""), "user") && json_get(d, "content")) {
            buf_clear(&tmp); bs_sess_text_of_json(json_get(d, "content"), &tmp);
            buf_printf(out, "## User\n\n%s\n\n", tmp.data && *tmp.data ? tmp.data : "[attached media]");
        } else if (!strcmp(tp, "assistant/message")) {
            const Json *msg = json_get(d, "message"), *c = json_get(msg, "content"); if (!c) continue;
            buf_clear(&tmp); bs_sess_text_of_json(c, &tmp); if (tmp.data) trim_ascii(tmp.data);
            if (tmp.data && *tmp.data) {
                const char *mdl = json_str(json_get(msg, "source"), "model", "");
                buf_printf(out, *mdl ? "## Assistant (%s)\n\n%s\n\n" : "## Assistant%s\n\n%s\n\n", *mdl ? mdl : "", tmp.data);
            }
            for (size_t j = 0; c->kind == J_ARR && j < c->u.arr.len; j++) {
                const Json *it = c->u.arr.items[j]; const char *ct = json_str(it, "type", "");
                if (strcmp(ct, "toolCall") && strcmp(ct, "tool_call")) continue;
                const char *tname = json_str(it, "name", ""); if (!*tname) tname = json_str(it, "toolName", "tool");
                const Json *args = json_get(it, "arguments"); if (!args) args = json_get(it, "input");
                buf_clear(&tmp); if (args) json_write(&tmp, args); else buf_puts(&tmp, "{}");
                buf_printf(out, "### Tool call: %s\n\n```json\n%.*s\n```\n\n", tname, (int)(tmp.len > 4000 ? 4000 : tmp.len), tmp.data ? tmp.data : "");
            }
        } else if (!strcmp(tp, "tool/result") && json_get(d, "message")) {
            const Json *msg = json_get(d, "message"); buf_clear(&tmp); bs_sess_text_of_json(json_get(msg, "content"), &tmp);
            buf_printf(out, "### Tool result%s\n\n```\n%.*s\n```\n\n", json_bool(msg, "isError", false) ? " (error)" : "",
                       (int)(tmp.len > 4000 ? 4000 : tmp.len), tmp.data ? tmp.data : "");
        } else if (!strcmp(tp, "turn/end")) {
            const Json *rsn = json_get(d, "reason");
            if (strcmp(json_str(rsn, "kind", "completed"), "completed"))
                buf_printf(out, "> **Error (turn %lld):** %s\n\n", (long long)json_i64(d, "turn", 0), json_str(rsn, "message", json_str(rsn, "code", "Turn ended with an error")));
        } else if (!strcmp(tp, "turn/error")) buf_printf(out, "> **Error:** %s\n\n", json_str(d, "message", json_str(d, "error", "Turn ended with an error")));
        else if (!strcmp(tp, "session/queue")) last_queue = json_get(d, "items");
    }
    if (last_queue && last_queue->kind == J_ARR && last_queue->u.arr.len > 0) {
        buf_puts(out, "## Queued\n\n");
        for (size_t i = 0; i < last_queue->u.arr.len; i++) if (last_queue->u.arr.items[i] && last_queue->u.arr.items[i]->kind == J_STR && last_queue->u.arr.items[i]->u.str.s[0]) buf_printf(out, "- %s\n", last_queue->u.arr.items[i]->u.str.s);
        buf_push_c(out, '\n');
    }
    buf_free(&tmp); arena_free(&a); return 0;
}

typedef struct { size_t turn; uint64_t input, output, total; char **models; size_t n_models; } TurnUsage;
typedef struct { TurnUsage *rows; size_t n_rows, cap_rows; } UsageAccum;
static int usage_event_cb(const char *line, size_t len, void *vctx) {
    UsageAccum *ua = (UsageAccum *)vctx; Arena a; arena_init(&a, 4096); int rc = 0;
    Json *ev = json_parse(&a, line, len, NULL, 0); const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    if (strcmp(tp, "assistant/message") && strcmp(tp, "assistant/attempt")) goto done;
    const Json *d = json_get(ev, "data"), *u = json_get(d, "usage"), *stream = (!u && d) ? json_get(d, "stream") : NULL;
    for (size_t i = (stream && stream->kind == J_ARR) ? stream->u.arr.len : 0; !u && i > 0; i--) {
        const Json *ch = json_get(stream->u.arr.items[i - 1], "chunk");
        if (!strcmp(json_str(ch, "type", ""), "usage")) u = json_get(ch, "usage");
    }
    if (!u) goto done;
    size_t tnum = (size_t)json_i64(d, "turn", 0);
    uint64_t inp = (uint64_t)json_i64(u, "inputTokens", 0), outp = (uint64_t)json_i64(u, "outputTokens", 0);
    int64_t tot_raw = json_i64(u, "totalTokens", -1); uint64_t tot = tot_raw >= 0 ? (uint64_t)tot_raw : (inp + outp);
    TurnUsage *row = NULL;
    for (size_t i = 0; i < ua->n_rows && !row; i++) if (ua->rows[i].turn == tnum) row = &ua->rows[i];
    if (!row) {
        if (ua->n_rows == ua->cap_rows) { size_t nc = ua->cap_rows ? ua->cap_rows * 2 : 16; TurnUsage *nr = realloc(ua->rows, nc * sizeof(*nr)); if (!nr) { rc = -1; goto done; } ua->rows = nr; ua->cap_rows = nc; }
        row = &ua->rows[ua->n_rows++]; memset(row, 0, sizeof(*row)); row->turn = tnum;
    }
    row->input += inp; row->output += outp; row->total += tot;
    const char *mdl = json_str(json_get(json_get(d, "message"), "source"), "model", "");
    if (*mdl) {
        bool seen = false; for (size_t k = 0; k < row->n_models && !seen; k++) seen = !strcmp(row->models[k], mdl);
        if (!seen) { char **nm = realloc(row->models, (row->n_models + 1) * sizeof(*nm)); if (nm) { row->models = nm; row->models[row->n_models++] = bs_strdup(mdl); } }
    }
done: arena_free(&a); return rc;
}
static int cmp_turn_usage(const void *pa, const void *pb) { const TurnUsage *a = pa, *b = pb; return (a->turn > b->turn) - (a->turn < b->turn); }

int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;
    UsageAccum ua = {0}; int rc = session_stream_events(meta.file, usage_event_cb, &ua);
    if (rc == 0 && ua.n_rows > 1) qsort(ua.rows, ua.n_rows, sizeof(*ua.rows), cmp_turn_usage);
    uint64_t si = 0, so = 0, st = 0; size_t matched = 0;
    for (size_t i = 0; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter) { matched++; si += ua.rows[i].input; so += ua.rows[i].output; st += ua.rows[i].total; }
    if (rc == 0 && turn_filter >= 0 && matched == 0) rc = -1;
    if (rc == 0 && as_json) {
        buf_push_c(out, '{'); bs_sess_json_str_kv(out, "session_id", meta.id, false); bs_sess_json_str_kv(out, "title", meta.title, true); buf_puts(out, ",\"turns\":[");
        for (size_t i = 0, f = 1; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter) {
            const TurnUsage *r = &ua.rows[i]; buf_printf(out, "%s{\"turn\":%zu,\"input\":%llu,\"output\":%llu,\"total\":%llu,\"models\":[", f ? "" : ",", r->turn, (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->total); f = 0;
            for (size_t k = 0; k < r->n_models; k++) { if (k > 0) buf_push_c(out, ','); buf_push_c(out, '"'); json_escape_append(out, r->models[k], strlen(r->models[k])); buf_push_c(out, '"'); }
            buf_puts(out, "]}");
        }
        buf_printf(out, "],\"input\":%llu,\"output\":%llu,\"total\":%llu}\n", (unsigned long long)si, (unsigned long long)so, (unsigned long long)st);
    } else if (rc == 0) {
        buf_printf(out, "session: %s (%s)\n", meta.id, meta.title);
        for (size_t i = 0; i < ua.n_rows; i++) if (turn_filter < 0 || (long)ua.rows[i].turn == turn_filter)
            buf_printf(out, "  turn %zu: in=%llu out=%llu total=%llu\n", ua.rows[i].turn, (unsigned long long)ua.rows[i].input, (unsigned long long)ua.rows[i].output, (unsigned long long)ua.rows[i].total);
        buf_printf(out, "total: in=%llu out=%llu total=%llu\n", (unsigned long long)si, (unsigned long long)so, (unsigned long long)st);
    }
    for (size_t i = 0; i < ua.n_rows; i++) str_list_free(ua.rows[i].models, ua.rows[i].n_models);
    free(ua.rows); return rc;
}
