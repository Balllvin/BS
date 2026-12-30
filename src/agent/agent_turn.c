#include "bs_agent.h"

void builtin_tool_ptc_sdk(const ToolContext *ctx, bool inc_sub, bool (*allow_fn)(const void *, const char *), const void *allow_ctx, Buf *out);
static bool allow_sdk_tool(const void *p, const char *n) { return bs_agent_tool_allowed((const AgentSession *)p, n); }
typedef struct { char prov[64], model[160], base[512], pin[65], tok[128]; } RunRoute;
static void sync_route_bufs(const AgentSession *s, RunRoute *r, bool full) {
    if (full) { snprintf(r->prov, sizeof(r->prov), "%s", s->provider); snprintf(r->model, sizeof(r->model), "%.159s", s->effective_model[0] ? s->effective_model : s->model); }
    snprintf(r->base, sizeof(r->base), "%s", s->active_base_url); snprintf(r->pin, sizeof(r->pin), "%s", s->active_pin); snprintf(r->tok, sizeof(r->tok), "%s", s->active_token);
}
static void build_system_prompt(const AgentSession *s, Buf *out) {
    char eh[128], ch[128]; tui_host_names(&s->cfg, eh, ch);
    buf_printf(out, "You are BS (`bscode` %s), a terminal coding agent running on host `%s`. Working directory: %s\n"
                    "Be concise, verify edits with real commands/tests, and never fabricate file paths or outputs.\n", BS_VERSION, eh[0] ? eh : "localhost", s->tctx.cwd);
    const char *hm = s->cfg.harness_mode; bool is_ptc = hm && !strcmp(hm, "ptc"), is_po = hm && !strcmp(hm, "ptc-only");
    if (is_ptc) buf_puts(out, "\nTool batching (PTC): `run_code` runs persistent async Python 3 (variables/imports persist across calls; show values with `inspect(...)`). Batch multi-file reads, searches, and multi-step tool pipelines via `await tools.<name>(...)` (`tools.read(...)` returns line-numbered text).\n"); else if (is_po) builtin_tool_ptc_sdk(&s->tctx, s->tctx.subagent_depth < 3 && s->cfg.max_agents != 1 && s->cfg.team, allow_sdk_tool, s, out);
    buf_puts(out, "\nTool usage rules:\n"
                  "- GUI/browser/TUI (`screen`): use `screen` for ALL GUI, browser, and terminal-UI work (strictly background; always call `screen(action=\"close\")` when finished; NEVER run `wtype`, `hyprctl`, or bare GUI windows via `bash`).\n"
                  "- `user_tiles`: strictly forbidden unless the user explicitly asks to view or change their 5 visible workspace tiles.\n"
                  "- Long-running commands: use `bash(background=true)`, `bg_job`, and `timer` instead of blocking foreground waits.\n"
                  "- Subagents: assign disjoint file ownership (single-writer); they run async and deliver results on completion (do NOT poll or wait with `timer` — do other work or reply without tools to auto-wake).\n"
                  "- Conversation history (`chat_search`): use `chat_search` to retrieve exact pre-compaction or previous-session messages and tool outputs.\n");
    bs_agent_append_agents_md(s->tctx.cwd, out);
    if (s->cfg.rules && s->cfg.rules[0]) buf_printf(out, "\nUser rules:\n%s\n", s->cfg.rules);
    if (s->extra_rules && s->extra_rules[0]) buf_printf(out, "\nAdditional instructions:\n%s\n", s->extra_rules);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    if (discover_skills(s->tctx.cwd, s->cfg.agents_skills, &sk, &n_sk) == 0 && n_sk > 0) {
        buf_puts(out, "\nAvailable skills (load via `skill` tool):\n"); for (size_t i = 0; i < n_sk; i++) buf_printf(out, "- %s: %s\n", sk[i].name, sk[i].description); free_skills(sk, n_sk);
    }
}
static uint64_t fnv1a_tool_sig(const char *name, const char *args, size_t *out_len) {
    uint64_t h = 14695981039346656037ULL; const char *n = name ? name : "", *a = args ? args : "";
    size_t nl = strlen(n), al = strlen(a);
    for (size_t i = 0; i < nl; i++) { h ^= (unsigned char)n[i]; h *= 1099511628211ULL; }
    h ^= (unsigned char)':'; h *= 1099511628211ULL;
    for (size_t i = 0; i < al; i++) { h ^= (unsigned char)a[i]; h *= 1099511628211ULL; }
    if (out_len) *out_len = nl + 1 + al;
    return h;
}
static int mark_interrupted(LlmErrorCode *c, char *e, size_t cap) { *c = LLM_INTERRUPTED; snprintf(e, cap, "interrupted"); return -1; }
static int check_compact_rc(AgentSession *s, int crc, LlmErrorCode *c, char *e, size_t cap) {
    if (crc == BS_COMPACT_LIVELOCK) { bs_agent_cancel_all_subs(s); *c = LLM_COMPACTION_LIVELOCK; snprintf(e, cap, "%s", s->last_err); bs_agent_emit_ev(s, "error", e, NULL, NULL, false); return -1; }
    return (crc < 0 && bs_agent_is_cancelled(s)) ? mark_interrupted(c, e, cap) : 0;
}
static bool is_subagent_tool(const char *name) { return name && (!strcmp(name, "subagent") || !strncmp(name, "subagent_", 9)); }
static bool is_ro_tool(const char *name) { return name && (!strcmp(name, "read") || !strcmp(name, "glob") || !strcmp(name, "grep") || !strcmp(name, "list_dir") || !strcmp(name, "chat_search")); }
static bool is_poll_observe_tool(const char *name, const char *args_json) {
    if (!name) return false;
    if (!strcmp(name, "timer")) return true;
    if ((strcmp(name, "bg_job") && strcmp(name, "screen")) || !args_json || !*args_json) return false;
    Arena a; arena_init(&a, 1024); Json *v = json_parse(&a, args_json, strlen(args_json), NULL, 0);
    const char *act = (v && v->kind == J_OBJ) ? json_str(v, "action", "") : "";
    bool ok = !strcmp(name, "bg_job") ? (!strcmp(act, "status") || !strcmp(act, "output") || !strcmp(act, "wait")) : !strcmp(act, "screenshot");
    arena_free(&a); return ok;
}
static int ptc_bridge_cb(const char *name, const char *args_json, Buf *out, void *ctx);
static int dispatch_tool_unified(AgentSession *s, const char *name, const char *args_json, Buf *out, bool *out_declined) {
    if (out_declined) *out_declined = false;
    if (bs_agent_is_cancelled(s)) { buf_puts(out, "[cancelled by user]"); return -1; }
    if (!bs_agent_tool_allowed(s, name)) { buf_printf(out, "tool disabled: %s", name); return -1; }
    if (!strcmp(name, "todo_write")) s->steps_since_todo = 0;
    if (!strncmp(name, "mcp__", 5)) {
        const char *rest = name + 5, *sep = strstr(rest, "__");
        for (size_t i = 0; sep && i < s->tctx.n_mcp_tools; i++) {
            if (strcmp(s->tctx.mcp_tools[i].name, name)) continue;
            size_t srv_len = (size_t)(sep - rest), ci = 0;
            for (size_t k = 0; k < s->cfg.n_mcp_servers && ci < s->tctx.n_mcp_clients; k++) {
                if (!s->cfg.mcp_servers[k].enabled) continue;
                McpClient *mc = s->tctx.mcp_clients[ci++];
                if (strlen(s->cfg.mcp_servers[k].name) == srv_len && !memcmp(s->cfg.mcp_servers[k].name, rest, srv_len)) {
                    if (!mc) { buf_printf(out, "MCP server disconnected: %.*s", (int)srv_len, rest); return -1; }
                    return mcp_call_tool(mc, sep + 2, args_json, out);
                }
            }
        }
        buf_printf(out, "unknown MCP tool: %s", name); return -1;
    }
    if (is_subagent_tool(name)) {
        if (s->tctx.subagent_depth >= 3 || s->cfg.max_agents == 1 || !s->cfg.team) { buf_puts(out, "subagent delegation disabled at this depth or max_agents=1"); return -1; }
        return bs_agent_run_subagent_one(s, NULL, args_json, out);
    }
    if (!strcmp(name, "run_code")) {
        Arena a; arena_init(&a, 2048); Json *v = json_parse(&a, args_json ? args_json : "", args_json ? strlen(args_json) : 0, NULL, 0);
        if (!v || v->kind != J_OBJ) { arena_free(&a); buf_puts(out, "run_code: invalid JSON arguments"); return -1; }
        const char *code = json_str(v, "code", ""); int timeout_ms = (int)json_i64(v, "timeout_ms", PTC_DEF_TIMEOUT_MS);
        int rc = *code ? ptc_run_for_ctx(&s->tctx, code, timeout_ms, ptc_bridge_cb, s, out) : (buf_puts(out, "run_code: missing code"), -1);
        arena_free(&a); return rc;
    }
    return run_builtin_tool(&s->tctx, name, args_json, out, out_declined);
}
static int ptc_bridge_cb(const char *name, const char *args_json, Buf *out, void *ctx) {
    AgentSession *s = (AgentSession *)ctx;
    if (!strcmp(name, "run_code")) { buf_puts(out, "nested run_code is not allowed; run Python directly or call tools.bash(...)"); return -1; }
    if (bs_agent_is_cancelled(s)) { buf_puts(out, "[cancelled by user]"); return -1; }
    bool dec = false; int rc = dispatch_tool_unified(s, name, args_json, out, &dec);
    if (dec) s->any_declined = true;
    return rc;
}
static void merge_live_stats(LiveStats *dst, const LiveStats *st) {
    LiveStats prev = *dst; *dst = *st;
    if (st->prompt_tokens == 0) { dst->prompt_tokens = prev.prompt_tokens; dst->cached_tokens = prev.cached_tokens; dst->cache_hit_pct = prev.cache_hit_pct; }
}
static void fill_session_avg_stats(const AgentSession *s, const LiveStats *cur, bool inc_cur, bool has_pr, LiveStats *dst) {
    if (dst != cur) *dst = *cur;
    double c_sec = (inc_cur && cur->total_ms > 0.0) ? cur->total_ms / 1000.0 : 0.0;
    double c_tok = !inc_cur ? 0.0 : cur->completion_tokens ? (double)cur->completion_tokens : (c_sec > 0.0 && cur->decode_tok_s > 0.0 ? cur->decode_tok_s * c_sec : 0.0);
    double tot_s = s->total_decode_s + c_sec, tot_t = s->total_decode_tok + c_tok;
    if (tot_s > 0.01 && tot_t > 0.0) dst->decode_tok_s = round((tot_t / tot_s) * 10.0) / 10.0;
    double sum_tt = s->total_ttft_ms + (inc_cur && cur->ttft_ms > 0.0 ? cur->ttft_ms : 0.0); size_t cnt_tt = s->n_ttft + (inc_cur && cur->ttft_ms > 0.0 ? 1 : 0);
    if (cnt_tt > 0) dst->ttft_ms = round((sum_tt / (double)cnt_tt) * 10.0) / 10.0;
    uint64_t tin = s->total_in + (has_pr ? cur->prompt_tokens : 0), tc = s->total_cached + (has_pr ? cur->cached_tokens : 0);
    if (tin > 0) { double p = round(((double)tc / (double)tin) * 1000.0) / 10.0; dst->cache_hit_pct = p > 100.0 ? 100.0 : p; }
}
static void on_llm_delta(const char *kind, const char *delta, const LiveStats *st, void *ctx) {
    AgentSession *s = (AgentSession *)ctx;
    if (st && st->has_stats) { bool hp = st->prompt_tokens > 0; LiveStats avg; merge_live_stats(&s->last_stats, st); fill_session_avg_stats(s, &s->last_stats, true, hp, &avg); s->last_stats = avg; bs_agent_emit_ev(s, "stats", NULL, NULL, &s->last_stats, true); }
    if (delta && *delta && (!strcmp(kind, "delta") || !strcmp(kind, "thinking"))) bs_agent_emit_ev(s, kind, delta, NULL, st, true);
}
static void record_assistant_step(AgentSession *s, size_t turn_num, const char *run_model, const ChatResponse *resp) {
    Buf amsg, aev; buf_init(&amsg); buf_init(&aev);
    buf_puts(&amsg, "{\"role\":\"assistant\",\"content\":"); bs_jstr_n(&amsg, resp->text.data ? resp->text.data : "", resp->text.len);
    if (resp->n_tool_calls > 0 && resp->thinking.len > 0) { buf_puts(&amsg, ",\"reasoning_content\":"); bs_jstr_n(&amsg, resp->thinking.data, resp->thinking.len); }
    if (resp->n_tool_calls > 0) { buf_puts(&amsg, ",\"tool_calls\":[");
        for (size_t i = 0; i < resp->n_tool_calls; i++) { const char *args = (resp->tool_calls[i].arguments && resp->tool_calls[i].arguments[0]) ? resp->tool_calls[i].arguments : "{}"; if (i) buf_push_c(&amsg, ','); buf_puts(&amsg, "{\"id\":"); bs_jstr(&amsg, resp->tool_calls[i].id); buf_puts(&amsg, ",\"type\":\"function\",\"function\":{\"name\":"); bs_jstr(&amsg, resp->tool_calls[i].name); buf_puts(&amsg, ",\"arguments\":"); bs_jstr(&amsg, args); buf_puts(&amsg, "}}"); }
        buf_push_c(&amsg, ']'); }
    buf_push_c(&amsg, '}'); bs_agent_history_push_take(s, &amsg);
    buf_printf(&aev, "{\"turn\":%zu,\"message\":{\"role\":\"assistant\",\"source\":{\"model\":", turn_num);
    bs_jstr(&aev, run_model); buf_puts(&aev, "},\"content\":[");
    bool first_blk = true;
    if (resp->thinking.len > 0) { buf_puts(&aev, "{\"type\":\"thinking\",\"thinking\":"); bs_jstr_n(&aev, resp->thinking.data, resp->thinking.len); buf_push_c(&aev, '}'); first_blk = false; }
    if (resp->text.len) { if (!first_blk) buf_push_c(&aev, ','); buf_puts(&aev, "{\"type\":\"text\",\"text\":"); bs_jstr_n(&aev, resp->text.data, resp->text.len); buf_push_c(&aev, '}'); first_blk = false; }
    for (size_t i = 0; i < resp->n_tool_calls; i++) {
        const char *args = (resp->tool_calls[i].arguments && resp->tool_calls[i].arguments[0]) ? resp->tool_calls[i].arguments : "{}";
        if (!first_blk) buf_push_c(&aev, ',');
        first_blk = false;
        buf_puts(&aev, "{\"type\":\"toolCall\",\"id\":"); bs_jstr(&aev, resp->tool_calls[i].id);
        buf_puts(&aev, ",\"name\":"); bs_jstr(&aev, resp->tool_calls[i].name); buf_puts(&aev, ",\"arguments\":"); bs_jstr(&aev, args); buf_push_c(&aev, '}');
    }
    double chp = isfinite(resp->stats.cache_hit_pct) ? resp->stats.cache_hit_pct : 0.0, tt = isfinite(resp->stats.ttft_ms) ? resp->stats.ttft_ms : 0.0;
    double tps = isfinite(resp->stats.decode_tok_s) ? resp->stats.decode_tok_s : 0.0, tm = isfinite(resp->stats.total_ms) ? resp->stats.total_ms : 0.0;
    buf_printf(&aev, "]},\"usage\":{\"inputTokens\":%llu,\"outputTokens\":%llu,\"cachedTokens\":%llu,\"cacheHitPct\":%.1f},\"perf\":{\"ttftMs\":%.1f,\"tokPerSec\":%.1f,\"totalMs\":%.1f}}",
               (unsigned long long)resp->stats.prompt_tokens, (unsigned long long)resp->stats.completion_tokens, (unsigned long long)resp->stats.cached_tokens, chp, tt, tps, tm);
    bs_agent_append_session_str(s, "assistant/message", aev.data); buf_free(&aev);
}
static bool is_fallback_err(LlmErrorCode c) {
    return c == LLM_RATE_LIMITED || c == LLM_DAILY_FREE_LIMIT || c == LLM_PROVIDER_ERROR || c == LLM_MODEL_NOT_FOUND ||
           c == LLM_CONTEXT_EXCEEDED || c == LLM_NO_IMAGE_INPUT || c == LLM_MODEL_ERROR;
}
static int run_llm_step(AgentSession *s, RunRoute *r, const char *sys_prompt, const char *tools_json, ChatResponse *resp) {
    int gslot = -2;
    if (s->cfg.max_total_agents > 0 && bs_route_uses_local_slot(&s->cfg, r->prov, r->base)) {
        gslot = bs_agent_slot_acquire(s->cfg.max_total_agents, s->tctx.cancel_flag);
        if (gslot == -1) { memset(resp, 0, sizeof(*resp)); return mark_interrupted(&resp->err_code, resp->err_msg, sizeof(resp->err_msg)); }
    }
    const ProviderConfig *pc = config_find_provider(&s->cfg, r->prov);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(r->prov);
    const char *eff_key = (r->pin[0] && r->tok[0]) ? r->tok : bs_agent_resolve_key(s, r->prov);
    int lrc = llm_stream_chat_ex(&s->cfg, r->prov, r->model, r->base, eff_key, api, r->pin[0] ? r->pin : NULL,
                                 sys_prompt, s->history, s->n_history, tools_json, s->effort, s->variant, s->tctx.cancel_flag, on_llm_delta, s, s->tctx.subagent_depth > 0, resp);
    if (lrc == 0 || bs_agent_is_cancelled(s) || !is_fallback_err(resp->err_code)) { bs_agent_slot_release(gslot); return lrc; }
    for (size_t fi = 0; fi < s->cfg.n_fallback_models && !bs_agent_is_cancelled(s); fi++) {
        RunRoute fr = {0}; void *ftm = NULL; char fvia[32] = "";
        split_model_target(s->cfg.fallback_models[fi], r->prov, fr.prov, sizeof(fr.prov), fr.model, sizeof(fr.model));
        const ProviderConfig *fpc = config_find_provider(&s->cfg, fr.prov);
        if (!strcmp(fr.prov, r->prov)) { snprintf(fr.base, sizeof(fr.base), "%s", r->base); snprintf(fr.pin, sizeof(fr.pin), "%s", r->pin); snprintf(fr.tok, sizeof(fr.tok), "%s", r->tok); }
        else if (!strcmp(fr.prov, s->provider)) sync_route_bufs(s, &fr, false);
        else if (fpc && fpc->has_tunnel) ftm = tunnel_mgr_open(&s->cfg, fr.prov, fr.base, sizeof(fr.base), fr.pin, sizeof(fr.pin), fr.tok, sizeof(fr.tok), fvia, sizeof(fvia));
        if (!fr.base[0]) base_url_for_provider(&s->cfg, fr.prov, fr.base, sizeof(fr.base));
        bool need_slot = s->cfg.max_total_agents > 0 && bs_route_uses_local_slot(&s->cfg, fr.prov, fr.base);
        if (!need_slot && gslot >= 0) { bs_agent_slot_release(gslot); gslot = -2; }
        else if (need_slot && gslot < 0) { gslot = bs_agent_slot_acquire(s->cfg.max_total_agents, s->tctx.cancel_flag); if (gslot == -1) { tunnel_mgr_close(ftm); break; } }
        char *fk = (fr.pin[0] && fr.tok[0]) ? NULL : get_api_key(&s->cfg, fr.prov); ChatResponse fresp;
        int frc = llm_stream_chat_ex(&s->cfg, fr.prov, fr.model, fr.base, fk ? fk : fr.tok, (fpc && fpc->api) ? fpc->api : provider_preset_api(fr.prov), fr.pin[0] ? fr.pin : NULL, sys_prompt, s->history, s->n_history, tools_json, s->effort, s->variant, s->tctx.cancel_flag, on_llm_delta, s, s->tctx.subagent_depth > 0, &fresp);
        free(fk); tunnel_mgr_close(ftm);
        if (frc == 0 || bs_agent_is_cancelled(s) || fresp.err_code == LLM_INTERRUPTED) { chat_response_free(resp); *resp = fresp; lrc = frc; if (frc == 0 && !ftm) *r = fr; break; }
        chat_response_free(&fresp);
    }
    bs_agent_slot_release(gslot);
    return lrc;
}
static void append_plan_mode_reminder(AgentSession *s, char **user_msg_ptr, const char *prompt, size_t n_imgs) {
    static const char *k_plan = "PLAN MODE ACTIVE: Read-only exploration only. Do NOT modify files or run mutating commands. Present a concise verified plan.";
    if (!s || s->tctx.mode != MODE_PLAN || s->n_history == 0) return;
    Buf b; buf_init(&b);
    if (n_imgs == 0) { Buf full; buf_init(&full); buf_printf(&full, "%s\n\n%s", prompt, k_plan); bs_agent_write_user_msg(&b, full.data, full.len); buf_free(&full); }
    else {
        const char *cur = s->history[s->n_history - 1]; size_t clen = cur ? strlen(cur) : 0;
        if (clen < 2 || cur[clen - 2] != ']' || cur[clen - 1] != '}') { buf_free(&b); return; }
        buf_push(&b, cur, clen - 2); buf_puts(&b, ",{\"type\":\"text\",\"text\":"); bs_jstr(&b, k_plan); buf_puts(&b, "}]}");
    }
    size_t ol = s->history[s->n_history - 1] ? strlen(s->history[s->n_history - 1]) : 0, nl = b.len;
    s->history_bytes = (s->history_bytes >= ol) ? (s->history_bytes - ol + nl) : nl;
    free(s->history[s->n_history - 1]); s->history[s->n_history - 1] = buf_take(&b, NULL);
    if (user_msg_ptr) *user_msg_ptr = s->history[s->n_history - 1];
}
static void push_tool_result(AgentSession *s, const char *cid, const char *txt, size_t len, bool log_ev, uint64_t dur_ms) {
    Buf m; buf_init(&m); buf_puts(&m, "{\"role\":\"tool\",\"tool_call_id\":"); bs_jstr(&m, cid);
    buf_puts(&m, ",\"content\":"); bs_jstr_n(&m, txt ? txt : "", len); buf_push_c(&m, '}'); bs_agent_history_push_take(s, &m);
    if (!log_ev) return;
    Buf e; buf_init(&e); buf_puts(&e, "{\"message\":{\"toolCallId\":"); bs_jstr(&e, cid);
    buf_puts(&e, ",\"content\":"); bs_jstr_n(&e, txt ? txt : "", len); buf_printf(&e, "},\"durationMs\":%llu}", (unsigned long long)dur_ms);
    bs_agent_append_session_str(s, "tool/result", e.data); buf_free(&e);
}
typedef struct { Buf out; uint64_t dur; size_t sub_idx; int rc; bool suppressed; } ToolSlot;
typedef struct { const ToolCall *tc; ToolContext lctx; Buf *out; int rc; bool declined; } RoTask;
typedef struct { RoTask *tasks; size_t count, next; pthread_mutex_t mu; } RoBatch;
static void *ro_worker(void *vctx) {
    RoBatch *b = (RoBatch *)vctx;
    for (;;) {
        pthread_mutex_lock(&b->mu); size_t idx = b->next++; pthread_mutex_unlock(&b->mu);
        if (idx >= b->count) break;
        RoTask *t = &b->tasks[idx];
        if (t->lctx.cancel_flag && *t->lctx.cancel_flag) { buf_puts(t->out, "[cancelled by user]"); t->rc = -1; continue; }
        t->rc = run_builtin_tool(&t->lctx, t->tc->name, (t->tc->arguments && t->tc->arguments[0]) ? t->tc->arguments : "{}", t->out, &t->declined);
    }
    return NULL;
}
static void run_ro_parallel_batch(AgentSession *s, const ChatResponse *resp, size_t start, size_t rlen,
                                  ToolSlot *slots, const RunRoute *r, char *pending_shot, size_t shot_cap) {
    RoTask *tasks = (RoTask *)calloc(rlen, sizeof(RoTask)); if (!tasks) abort();
    size_t base_sa = s->tctx.n_session_allows;
    for (size_t k = 0; k < rlen; k++) {
        const ToolCall *tc = &resp->tool_calls[start + k];
        tasks[k].tc = tc; tasks[k].lctx = s->tctx; tasks[k].lctx.last_screenshot[0] = '\0'; tasks[k].out = &slots[start + k].out;
        tasks[k].lctx.session_allows = base_sa ? (char **)calloc(base_sa, sizeof(char *)) : NULL;
        tasks[k].lctx.n_session_allows = tasks[k].lctx.session_allows ? base_sa : 0;
        for (size_t j = 0; j < tasks[k].lctx.n_session_allows; j++) tasks[k].lctx.session_allows[j] = bs_strdup(s->tctx.session_allows[j]);
        bs_agent_emit_ev(s, "tool_start", tc->arguments, tc->name, NULL, true);
    }
    RoBatch batch = { .tasks = tasks, .count = rlen, .next = 0 }; pthread_mutex_init(&batch.mu, NULL);
    size_t nw = rlen < 4 ? rlen : 4, spawned = 0; pthread_t ths[4];
    for (size_t w = 0; w < nw; w++) if (pthread_create(&ths[spawned], NULL, ro_worker, &batch) == 0) spawned++;
    if (spawned == 0) ro_worker(&batch); else for (size_t w = 0; w < spawned; w++) pthread_join(ths[w], NULL);
    pthread_mutex_destroy(&batch.mu); bool vis = model_supports_vision(&s->cfg, r->prov, r->model);
    for (size_t k = 0; k < rlen; k++) {
        for (size_t j = base_sa; j < tasks[k].lctx.n_session_allows; j++) {
            char *rule = tasks[k].lctx.session_allows[j]; bool dup = false;
            for (size_t m = 0; rule && m < s->tctx.n_session_allows; m++) if (!strcmp(s->tctx.session_allows[m], rule)) { dup = true; break; }
            if (rule && !dup) { char **na = (char **)realloc(s->tctx.session_allows, (s->tctx.n_session_allows + 1) * sizeof(char *)); if (na) { s->tctx.session_allows = na; s->tctx.session_allows[s->tctx.n_session_allows++] = rule; rule = NULL; } }
            free(rule);
        }
        for (size_t j = 0; j < base_sa && j < tasks[k].lctx.n_session_allows; j++) free(tasks[k].lctx.session_allows[j]);
        free(tasks[k].lctx.session_allows); if (tasks[k].declined) s->any_declined = true;
        if (tasks[k].lctx.last_screenshot[0] && !strcmp(tasks[k].tc->name, "read") && vis) snprintf(pending_shot, shot_cap, "%s", tasks[k].lctx.last_screenshot);
        slots[start + k].rc = tasks[k].rc; bs_agent_emit_ev(s, "tool_end", tasks[k].out->data, tasks[k].tc->name, NULL, tasks[k].rc == 0);
    }
    free(tasks);
}
static bool repeat_check_inc(const AgentSession *s, const ToolCall *tc, uint64_t *last_hash, size_t *last_len, size_t *rep_count, size_t max_rep, bool *rep_nudge_out) {
    size_t slen = 0; uint64_t sh = fnv1a_tool_sig(tc->name, tc->arguments, &slen);
    if (*rep_count > 0 && sh == *last_hash && slen == *last_len) {
        if (++(*rep_count) >= max_rep) { *rep_count = 0; *rep_nudge_out = true; bs_agent_emit_ev(s, "status", "nudging model past repeated tool call...", tc->name, NULL, true); return true; }
    } else { *last_hash = sh; *last_len = slen; *rep_count = 1; }
    return false;
}
static void execute_tool_calls(AgentSession *s, const ChatResponse *resp, const RunRoute *r,
                               uint64_t *last_hash, size_t *last_len, size_t *rep_count, size_t max_rep,
                               char *pending_shot, size_t shot_cap, bool *rep_nudge_out) {
    s->tctx.session_file = s->session_file; s->tctx.history = s->history; s->tctx.n_history = s->n_history;
    size_t n = resp->n_tool_calls, n_sub = 0;
    ToolSlot *slots = (ToolSlot *)calloc(n, sizeof(ToolSlot));
    SubagentCallReq *sub_reqs = NULL;
    bool no_deny = (!s->cfg.deny_rules || s->cfg.n_deny_rules == 0);
    for (size_t i = 0; i < n; i++) {
        if (slots[i].suppressed) continue;
        const ToolCall *tc = &resp->tool_calls[i]; const char *ta = (tc->arguments && tc->arguments[0]) ? tc->arguments : "{}";
        if (is_subagent_tool(tc->name)) {
            if (repeat_check_inc(s, tc, last_hash, last_len, rep_count, max_rep, rep_nudge_out)) { slots[i].suppressed = true; continue; }
            if (s->tctx.subagent_depth >= 3 || s->cfg.max_agents == 1 || !s->cfg.team) {
                bs_agent_emit_ev(s, "tool_start", ta, tc->name, NULL, true);
                buf_puts(&slots[i].out, "subagent delegation disabled at this depth or max_agents=1");
                bs_agent_emit_ev(s, "tool_end", slots[i].out.data, tc->name, NULL, false);
            } else {
                if (!sub_reqs) sub_reqs = (SubagentCallReq *)calloc(n, sizeof(SubagentCallReq));
                slots[n_sub].sub_idx = i; sub_reqs[n_sub].tc_id = tc->id; sub_reqs[n_sub].args_json = ta; buf_init(&sub_reqs[n_sub++].out);
            }
            continue;
        }
        bool is_todo = tc->name && !strcmp(tc->name, "todo_write"), is_poll = !is_todo && is_poll_observe_tool(tc->name, ta);
        if (is_poll) {
            size_t slen = 0; uint64_t sh = fnv1a_tool_sig(tc->name, tc->arguments, &slen);
            if (*rep_count > 0 && sh == *last_hash && slen == *last_len && (*rep_count + 1) >= max_rep) {
                *rep_count = 0; *rep_nudge_out = true; slots[i].suppressed = true;
                bs_agent_emit_ev(s, "status", "nudging model past repeated tool call...", tc->name, NULL, true); continue;
            }
        } else if (!is_todo && repeat_check_inc(s, tc, last_hash, last_len, rep_count, max_rep, rep_nudge_out)) { slots[i].suppressed = true; continue; }
        if (bs_agent_is_cancelled(s)) { buf_puts(&slots[i].out, "[cancelled by user]"); continue; }
        if (no_deny && is_ro_tool(tc->name) && bs_agent_tool_allowed(s, tc->name)) {
            size_t j = i + 1;
            while (j < n && is_ro_tool(resp->tool_calls[j].name) && bs_agent_tool_allowed(s, resp->tool_calls[j].name)) {
                if (repeat_check_inc(s, &resp->tool_calls[j], last_hash, last_len, rep_count, max_rep, rep_nudge_out)) { slots[j].suppressed = true; break; }
                j++;
            }
            if (j - i >= 2) { uint64_t t0 = now_mono_ms(); run_ro_parallel_batch(s, resp, i, j - i, slots, r, pending_shot, shot_cap); uint64_t dt = now_mono_ms() - t0; for (size_t k = i; k < j; k++) slots[k].dur = dt; i = j - 1; continue; }
        }
        bs_agent_emit_ev(s, "tool_start", ta, tc->name, NULL, true); uint64_t t0 = now_mono_ms();
        bool declined = false; int trc = dispatch_tool_unified(s, tc->name, ta, &slots[i].out, &declined);
        slots[i].rc = trc; slots[i].dur = now_mono_ms() - t0; if (declined) s->any_declined = true;
        if (is_poll) {
            if (trc == 0) { *rep_count = 0; *last_hash = 0; *last_len = 0; }
            else { size_t slen = 0; uint64_t sh = fnv1a_tool_sig(tc->name, tc->arguments, &slen); *rep_count = (*rep_count > 0 && sh == *last_hash && slen == *last_len) ? (*rep_count + 1) : 1; *last_hash = sh; *last_len = slen; }
        }
        if (s->tctx.last_screenshot[0]) {
            if ((!strcmp(tc->name, "screen") || !strcmp(tc->name, "run_code") || !strcmp(tc->name, "read")) &&
                model_supports_vision(&s->cfg, r->prov, r->model)) snprintf(pending_shot, shot_cap, "%s", s->tctx.last_screenshot);
            s->tctx.last_screenshot[0] = '\0';
        }
        bs_agent_emit_ev(s, "tool_end", slots[i].out.data, tc->name, NULL, trc == 0);
    }
    if (n_sub > 0) {
        if (bs_agent_is_cancelled(s)) { for (size_t k = 0; k < n_sub; k++) { buf_puts(&slots[slots[k].sub_idx].out, "[cancelled by user]"); buf_free(&sub_reqs[k].out); } }
        else { uint64_t t0 = now_mono_ms(); bs_agent_run_subagent_batch(s, sub_reqs, n_sub); uint64_t dt = now_mono_ms() - t0; for (size_t k = 0; k < n_sub; k++) { slots[slots[k].sub_idx].out = sub_reqs[k].out; slots[slots[k].sub_idx].rc = sub_reqs[k].rc; slots[slots[k].sub_idx].dur = dt; } }
    }
    static const char *k_rep = "[harness recovery] Repeated identical tool call suppressed; try a different command or fix the issue.";
    for (size_t i = 0; i < n; i++) {
        const char *cid = resp->tool_calls[i].id ? resp->tool_calls[i].id : "";
        if (slots[i].suppressed) push_tool_result(s, cid, k_rep, strlen(k_rep), false, 0); else { push_tool_result(s, cid, slots[i].out.data, slots[i].out.len, true, slots[i].dur); if (!bs_agent_is_cancelled(s)) bs_agent_liveness_record_tool(s, cid, resp->tool_calls[i].name, resp->tool_calls[i].arguments, slots[i].out.data, slots[i].out.len, slots[i].rc); }
        buf_free(&slots[i].out);
    }
    free(slots); free(sub_reqs);
}
int bs_native_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) { return -1; }
    s->last_err[0] = '\0';
    if (bs_agent_is_cancelled(s)) { if (out_code) *out_code = LLM_INTERRUPTED; snprintf(s->last_err, sizeof(s->last_err), "interrupted"); return -1; }
    RunRoute r = {0}; void *vis_tm = NULL; char vvia[32] = ""; bs_harness_cache_ui(s); sync_route_bufs(s, &r, true);
    bool has_img = false; for (size_t i = 0; i < n_imgs; i++) if (!imgs[i].mime || strcmp(imgs[i].mime, "application/pdf") != 0) has_img = true;
    if (has_img && !model_supports_vision(&s->cfg, r.prov, r.model) && s->cfg.vision_model && s->cfg.vision_model[0]) {
        split_model_target(s->cfg.vision_model, s->provider, r.prov, sizeof(r.prov), r.model, sizeof(r.model));
        if (!strcmp(r.prov, s->provider)) sync_route_bufs(s, &r, false);
        else { r.base[0] = r.pin[0] = r.tok[0] = '\0'; const ProviderConfig *vpc = config_find_provider(&s->cfg, r.prov); if (vpc && vpc->has_tunnel) vis_tm = tunnel_mgr_open(&s->cfg, r.prov, r.base, sizeof(r.base), r.pin, sizeof(r.pin), r.tok, sizeof(r.tok), vvia, sizeof(vvia)); if (!r.base[0]) base_url_for_provider(&s->cfg, r.prov, r.base, sizeof(r.base)); }
    }
    Buf eff_p; buf_init(&eff_p); ImageAttachment *kept_imgs = NULL;
    const ImageAttachment *use_imgs = imgs; size_t use_n_imgs = n_imgs; const char *use_prompt = prompt;
    if (n_imgs > 0) { bool ok_v = model_supports_vision(&s->cfg, r.prov, r.model), ok_p = model_supports_pdf(&s->cfg, r.prov, r.model); size_t d_img = 0, d_pdf = 0, kept = 0;
        for (size_t i = 0; i < n_imgs; i++) { bool is_p = imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf"); if ((is_p && ok_p) || (!is_p && ok_v)) kept++; else if (is_p) d_pdf++; else d_img++; }
        if (d_img || d_pdf) { const char *kind = (d_img && d_pdf) ? "image/PDF" : (d_pdf ? "PDF" : "image");
            if (kept == 0 && bs_str_is_blank(prompt, strlen(prompt))) { if (out_code) *out_code = LLM_NO_IMAGE_INPUT; char em[96]; snprintf(em, sizeof(em), "selected model does not support %s input", kind); snprintf(s->last_err, sizeof(s->last_err), "%s", em); bs_agent_emit_ev(s, "error", em, NULL, NULL, false); buf_free(&eff_p); return -1; }
            if (kept > 0) { kept_imgs = (ImageAttachment *)calloc(kept, sizeof(ImageAttachment)); size_t ki = 0; for (size_t i = 0; i < n_imgs; i++) { bool is_p = imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf"); if ((is_p && ok_p) || (!is_p && ok_v)) kept_imgs[ki++] = imgs[i]; } }
            use_imgs = kept_imgs; use_n_imgs = kept; char sm[288]; snprintf(sm, sizeof(sm), "note: stripped %zu unsupported %s attachment(s) for %s; continuing with text", d_img + d_pdf, kind, r.model);
            bs_agent_emit_ev(s, "status", sm, NULL, NULL, true); buf_printf(&eff_p, "[Note: %zu %s attachment(s) omitted because model %s does not support %s input; continue using text and tools.]\n\n%s", d_img + d_pdf, kind, r.model, kind, prompt); use_prompt = eff_p.data; } }
    size_t turn_num = s->turns + 1;
    Buf ts_ev; buf_init(&ts_ev); buf_printf(&ts_ev, "{\"turn\":%zu,\"harness\":", turn_num); bs_jstr(&ts_ev, s->harness[0] ? s->harness : "native"); buf_push_c(&ts_ev, '}'); bs_agent_append_session_str(s, "turn/start", ts_ev.data); buf_free(&ts_ev);
    if (s->resumed_interrupted) {
        s->resumed_interrupted = false; bs_agent_emit_ev(s, "status", "resumed after interrupted turn", NULL, NULL, true);
        static const char k_int[] = "<system-reminder>Previous session turn was interrupted before completing; verify any half-finished tool work and note that prior background subagents are no longer running.</system-reminder>";
        bs_agent_push_user_msg(s, k_int, sizeof(k_int) - 1);
    }
    char *user_msg_ptr = bs_agent_push_user_turn_msg(s, turn_num, use_prompt, use_imgs, use_n_imgs);
    if (s->tctx.mode == MODE_PLAN) append_plan_mode_reminder(s, &user_msg_ptr, use_prompt, use_n_imgs);
    char **transient_imgs = NULL; size_t n_transient_imgs = 0;
    Buf sys, tools_buf; buf_init(&sys); buf_init(&tools_buf); build_system_prompt(s, &sys);
    bool is_ptc = s->cfg.harness_mode && !strcmp(s->cfg.harness_mode, "ptc"), is_po = s->cfg.harness_mode && !strcmp(s->cfg.harness_mode, "ptc-only");
    if (is_po) { if (bs_agent_tool_allowed(s, "run_code")) builtin_tool_schemas(&s->tctx, true, false, &tools_buf); else buf_puts(&tools_buf, "[]"); } else bs_agent_build_tools_array(s, is_ptc, s->tctx.subagent_depth < 3 && s->cfg.max_agents != 1 && s->cfg.team, &tools_buf);
    s->prompt_floor_tokens = (sys.len + tools_buf.len + 3) / 4;
    size_t max_steps = s->cfg.max_steps, max_rep = s->cfg.max_repeat_tool_calls ? s->cfg.max_repeat_tool_calls : 5;
    size_t cont_budget = s->cfg.auto_continue, rep_count = 0, last_call_len = 0;
    uint64_t last_call_hash = 0; char final_err[512] = "";
    int exit_rc = 0, consec_errs = 0, step_ext = 0, empty_retries = 0;
    LlmErrorCode final_code = LLM_OK; bool compacted_retry = false, saw_think = false;
    bs_agent_sanitize_history(s, false);
    for (size_t step = 0; !max_steps || step < max_steps; ) {
        bs_agent_drain_completed_subs(s, turn_num);
        if (ptc_take_state_lost(&s->tctx)) { static const char k_ptc[] = "<system-reminder>The persistent run_code Python environment was reset; prior variables and imports are no longer defined.</system-reminder>"; bs_agent_push_user_msg(s, k_ptc, sizeof(k_ptc) - 1); bs_agent_sanitize_history(s, false); }
        if (bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
        if (s->tctx.bg_flag) __atomic_store_n(s->tctx.bg_flag, 0, __ATOMIC_RELEASE);
        if (s->cfg.compact_threshold > 0) { size_t trig = bs_agent_compact_trigger_tokens(s, context_window_for(&s->cfg, r.prov, r.model)); if (trig > 0 && bs_agent_current_tokens(s) >= trig && check_compact_rc(s, bs_native_compact(s), &final_code, final_err, sizeof(final_err)) < 0) { exit_rc = -1; break; } }
        if (bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
        ChatResponse resp; int lrc = run_llm_step(s, &r, sys.data, tools_buf.data, &resp);
        if (lrc != 0 || resp.err_code != LLM_OK) {
            final_code = resp.err_code != LLM_OK ? resp.err_code : LLM_PROVIDER_ERROR;
            int retry_after_ms = resp.retry_after_ms, http_st = resp.http_status;
            const char *emsg = resp.err_msg[0] ? resp.err_msg : llm_error_code_str(final_code);
            if (http_st >= 400 && !strstr(emsg, "HTTP ")) snprintf(final_err, sizeof(final_err), "HTTP %d: %.*s", http_st, (int)bs_utf8_trunc_len(emsg, 480), emsg);
            else snprintf(final_err, sizeof(final_err), "%s", emsg);
            chat_response_free(&resp);
            if (final_code == LLM_INTERRUPTED || bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
            if (bs_agent_recover_llm_error(s, &final_code, final_err, sizeof(final_err), ++consec_errs, retry_after_ms, &compacted_retry)) {
                if (final_code == LLM_PROVIDER_ERROR) {
                    http_pool_clear(); const ProviderConfig *rpc = config_find_provider(&s->cfg, s->provider);
                    if (!strcmp(r.prov, s->provider) && ((rpc && rpc->has_tunnel) || s->active_pin[0])) { agent_refresh_route(s); sync_route_bufs(s, &r, false); }
                }
                continue;
            }
            if (final_code == LLM_COMPACTION_LIVELOCK) bs_agent_cancel_all_subs(s);
            if (final_code != LLM_INTERRUPTED) bs_agent_emit_ev(s, "error", final_err, NULL, NULL, false);
            exit_rc = -1; break;
        }
        if (bs_agent_is_cancelled(s)) { chat_response_free(&resp); exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
        consec_errs = 0; final_code = LLM_OK; final_err[0] = '\0';
        s->total_in += resp.stats.prompt_tokens; s->total_out += resp.stats.completion_tokens; s->total_cached += resp.stats.cached_tokens;
        if (resp.stats.total_ms > 0.0) { s->total_decode_tok += (double)resp.stats.completion_tokens; s->total_decode_s += resp.stats.total_ms / 1000.0; }
        else if (resp.stats.decode_tok_s > 0.0 && resp.stats.completion_tokens > 0) { s->total_decode_tok += (double)resp.stats.completion_tokens; s->total_decode_s += (double)resp.stats.completion_tokens / resp.stats.decode_tok_s; }
        if (s->total_decode_s > 0.0) s->avg_tok_s = round((s->total_decode_tok / s->total_decode_s) * 10.0) / 10.0;
        if (resp.stats.has_stats && resp.stats.ttft_ms > 0.0) { s->total_ttft_ms += resp.stats.ttft_ms; s->n_ttft++; s->avg_ttft_ms = round((s->total_ttft_ms / (double)s->n_ttft) * 10.0) / 10.0; }
        if (resp.stats.has_stats) { merge_live_stats(&s->last_stats, &resp.stats); fill_session_avg_stats(s, &s->last_stats, false, false, &s->last_stats); }
        bs_agent_emit_ev(s, "stats", NULL, NULL, &s->last_stats, true);
        if (resp.n_tool_calls == 0 && bs_str_is_blank(resp.text.data, resp.text.len)) {
            if (resp.thinking.len > 0) saw_think = true;
            chat_response_free(&resp);
            if (empty_retries < 3) {
                empty_retries++; bs_agent_emit_ev(s, "status", "empty model response; retrying...", NULL, NULL, true);
                if (empty_retries == 1) bs_agent_history_push(s, "{\"role\":\"user\",\"content\":\"Your previous response was empty. Please provide your final answer.\"}");
                bs_agent_sanitize_history(s, false);
                if (!bs_agent_sleep_interruptible(250 * empty_retries, s->tctx.cancel_flag)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
                continue;
            }
            if (saw_think) {
                static const char k_th[] = "[Model finished reasoning without producing a final text answer; ask it to continue or switch models.]";
                bs_agent_emit_ev(s, "delta", k_th, NULL, NULL, true); if (out_final) buf_puts(out_final, k_th);
                ChatResponse th_r; memset(&th_r, 0, sizeof(th_r)); buf_init(&th_r.text); buf_puts(&th_r.text, k_th);
                record_assistant_step(s, turn_num, r.model, &th_r); chat_response_free(&th_r); exit_rc = 0; break;
            }
            final_code = LLM_MODEL_ERROR; snprintf(final_err, sizeof(final_err), "model returned empty response");
            bs_agent_emit_ev(s, "error", final_err, NULL, NULL, false); exit_rc = -1; break;
        }
        empty_retries = 0; saw_think = false; record_assistant_step(s, turn_num, r.model, &resp); bs_agent_liveness_on_step(s); s->steps_since_todo++;
        if (resp.n_tool_calls == 0) {
            if (out_final && resp.text.len) { if (out_final->len && strcmp(resp.finish_reason, "length")) buf_puts(out_final, "\n\n"); buf_push(out_final, resp.text.data, resp.text.len); }
            if (!strcmp(resp.finish_reason, "length") && cont_budget > 0) { cont_budget--; chat_response_free(&resp); bs_agent_history_push(s, "{\"role\":\"user\",\"content\":\"Continue.\"}"); compacted_retry = false; if (!max_steps || step + 1 < max_steps) step++; continue; }
            chat_response_free(&resp);
            if (bs_agent_drain_completed_subs(s, turn_num) > 0) { compacted_retry = false; if (!max_steps || step + 1 < max_steps) step++; continue; }
            size_t n_act = bs_agent_active_sub_count(s);
            if (n_act > 0) {
                char wm[96]; snprintf(wm, sizeof(wm), "waiting for %zu background subagent%s...", n_act, n_act == 1 ? "" : "s");
                bs_agent_emit_ev(s, "status", wm, NULL, NULL, true); int wrc = bs_agent_wait_any_sub(s);
                if (wrc < 0 || bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
                if (wrc > 0) { bs_agent_drain_completed_subs(s, turn_num); compacted_retry = false; if (!max_steps || step + 1 < max_steps) step++; continue; }
            }
            exit_rc = 0; break;
        }
        bool rep_nudge = false; char pending_shot[PATH_MAX] = "";
        execute_tool_calls(s, &resp, &r, &last_call_hash, &last_call_len, &rep_count, max_rep, pending_shot, sizeof(pending_shot), &rep_nudge);
        chat_response_free(&resp);
        if (bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
        if (rep_nudge) bs_agent_push_recovery_msg(s, "repeated identical tool call loop detected; use a different approach or fix the underlying issue.");
        else if (pending_shot[0]) {
            ImageAttachment ss; char serr[256] = "";
            if (load_image_attachment(pending_shot, &ss, serr, sizeof(serr)) == 0) {
                Buf vmsg; buf_init(&vmsg);
                buf_printf(&vmsg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[screen screenshot attached]\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:%s;base64,%s\"}}]}", ss.mime, ss.b64);
                bs_agent_history_push_take(s, &vmsg);
                char **np = (char **)realloc(transient_imgs, (n_transient_imgs + 1) * sizeof(char *));
                if (np) { transient_imgs = np; transient_imgs[n_transient_imgs++] = s->history[s->n_history - 1]; }
                image_attachment_free(&ss);
            } else {
                Buf nt; buf_init(&nt); buf_printf(&nt, "[Screenshot attachment failed (%s): %s]", pending_shot, serr[0] ? serr : "could not load image");
                bs_agent_push_user_msg(s, nt.data, nt.len); bs_agent_emit_ev(s, "status", nt.data, NULL, NULL, false); buf_free(&nt);
            }
        }
        if (!rep_nudge && s->steps_since_todo >= 64 && s->tctx.todos_json &&
            (strstr(s->tctx.todos_json, "\"pending\"") || strstr(s->tctx.todos_json, "\"in_progress\""))) {
            s->steps_since_todo = 0;
            static const char k_todo[] = "<system-reminder>Your todo list has pending/in_progress items not updated in 64 steps. Call todo_write to update completed items or clear stale tasks.</system-reminder>";
            bs_agent_push_user_msg(s, k_todo, sizeof(k_todo) - 1); bs_agent_sanitize_history(s, false);
        }
        compacted_retry = false; step++;
        if (max_steps && step >= max_steps) {
            if (step_ext < 3) {
                step_ext++; max_steps += 40;
                if (check_compact_rc(s, bs_native_compact(s), &final_code, final_err, sizeof(final_err)) < 0) { exit_rc = -1; break; }
                bs_agent_push_recovery_msg(s, "step budget reached; history compacted and budget extended so you can finish cleanly.");
                bs_agent_sanitize_history(s, false); bs_agent_emit_ev(s, "status", "compacted & extending step budget...", NULL, NULL, true); continue;
            }
            bs_agent_emit_ev(s, "status", "step limit reached; requesting final summary...", NULL, NULL, true);
            bs_agent_history_push(s, "{\"role\":\"user\",\"content\":\"[Harness] Maximum step limit reached. Without calling tools, summarize completed work, remaining work, and exact next steps.\"}");
            bs_agent_sanitize_history(s, false);
            ChatResponse sresp; int src = run_llm_step(s, &r, sys.data, NULL, &sresp);
            if (src == 0 && sresp.err_code == LLM_OK && !bs_str_is_blank(sresp.text.data, sresp.text.len)) {
                s->total_in += sresp.stats.prompt_tokens; s->total_out += sresp.stats.completion_tokens; s->total_cached += sresp.stats.cached_tokens;
                record_assistant_step(s, turn_num, r.model, &sresp);
                if (out_final) buf_push(out_final, sresp.text.data, sresp.text.len);
                chat_response_free(&sresp); exit_rc = 0; break;
            }
            chat_response_free(&sresp);
            if (bs_agent_is_cancelled(s)) { exit_rc = mark_interrupted(&final_code, final_err, sizeof(final_err)); break; }
            final_code = LLM_MAX_STEPS; snprintf(final_err, sizeof(final_err), "max_steps reached");
            bs_agent_emit_ev(s, "error", final_err, NULL, NULL, false); exit_rc = -1;
        }
    }
    bs_agent_evict_turn_blobs(s, use_prompt, user_msg_ptr, use_n_imgs, transient_imgs, n_transient_imgs);
    s->turns++;
    Buf te_ev; buf_init(&te_ev);
    if (exit_rc == 0) buf_printf(&te_ev, "{\"turn\":%zu,\"reason\":{\"kind\":\"completed\"}}", turn_num);
    else { const char *cs = llm_error_code_str(final_code), *ms = final_err[0] ? final_err : cs; if (final_err[0]) { snprintf(s->last_err, sizeof(s->last_err), "%s", final_err); } buf_printf(&te_ev, "{\"turn\":%zu,\"reason\":{\"kind\":\"error\",\"code\":", turn_num); bs_jstr(&te_ev, cs); buf_puts(&te_ev, ",\"message\":"); bs_jstr(&te_ev, ms); buf_puts(&te_ev, "}}"); }
    bs_agent_append_session_str(s, "turn/end", te_ev.data);
    tunnel_mgr_close(vis_tm); buf_free(&te_ev); buf_free(&sys); buf_free(&tools_buf); buf_free(&eff_p); free(kept_imgs);
    if (out_code) *out_code = final_code;
    return exit_rc;
}
