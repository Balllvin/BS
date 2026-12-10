#include "agent_int.h"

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
