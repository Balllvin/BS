#include "bs_agent.h"

#define CODEX_INIT_TO_MS    15000
#define CODEX_THREAD_TO_MS  20000
#define CODEX_TURN_TO_MS    20000
#define CODEX_COMPACT_TO_MS 30000
#define CODEX_INTERRUPT_MS  1500

typedef struct {
    BsProc proc;
    bool alive, policy_dirty;
    uint64_t next_id;
    char thread_id[128], active_turn_id[128], cwd[PATH_MAX], provider[64], req_model[160], model[160], sent_policy[32], err_msg[512];
    ModeId last_mode;
    SandboxPreset last_sandbox;
} CodexRt;

typedef struct {
    Buf *out_final, asst_text, asst_think;
    uint64_t t_start, t_first, sum_in, sum_out, sum_cch;
    bool saw_usage, saw_text_delta, turn_done, emitted_err;
    int exit_rc;
    LlmErrorCode code;
    char err_msg[512], last_err[512];
} CodexTurn;

static const char *codex_policy_str(ModeId mode) {
    return (mode == MODE_ALWAYS_APPROVE || mode == MODE_DONT_ASK || mode == MODE_PLAN) ? "never" : "on-request";
}
static const char *codex_sandbox_str(SandboxPreset sb) {
    return sb == SANDBOX_READ_ONLY ? "read-only" : sb == SANDBOX_DANGER_FULL_ACCESS ? "danger-full-access" : "workspace-write";
}
static bool codex_valid_effort(const char *e) {
    return e && (!strcmp(e, "low") || !strcmp(e, "medium") || !strcmp(e, "high") || !strcmp(e, "xhigh"));
}
static uint64_t codex_next_id(CodexRt *rt) { if (!rt->next_id) rt->next_id = 1; return rt->next_id++; }
static const char *jobj_str(const Json *o, const char *k, const char *def) { return (o && o->kind == J_OBJ) ? json_str(o, k, def) : def; }
static const Json *jobj_get(const Json *o, const char *k) { return (o && o->kind == J_OBJ) ? json_get(o, k) : NULL; }
static bool codex_id_eq(const Json *id_v, uint64_t want) {
    if (!id_v) return false;
    if (id_v->kind == J_NUM) return id_v->u.num >= 0.0 && id_v->u.num < 9007199254740992.0 && (uint64_t)id_v->u.num == want && id_v->u.num == (double)want;
    if (id_v->kind == J_STR && id_v->u.str.s) {
        char *end = NULL; errno = 0; unsigned long long v = strtoull(id_v->u.str.s, &end, 10);
        return errno == 0 && end && end != id_v->u.str.s && *end == '\0' && (uint64_t)v == want;
    }
    return false;
}
static uint64_t codex_u64_any(const Json *obj, const char *k1, const char *k2, const char *k3, const char *k4) {
    const char *keys[4] = { k1, k2, k3, k4 };
    for (int k = 0; k < 4; k++) {
        const Json *v = keys[k] ? jobj_get(obj, keys[k]) : NULL;
        if (v && v->kind == J_NUM && v->u.num >= 0.0 && v->u.num < 18446744073709551616.0) return (uint64_t)v->u.num;
    }
    return 0;
}
static const char *codex_err_text(const Json *obj, const char *fallback) {
    if (!obj) return fallback;
    if (obj->kind == J_STR && obj->u.str.s && obj->u.str.s[0]) return obj->u.str.s;
    if (obj->kind == J_OBJ) {
        const char *m = json_str(obj, "message", NULL); if (m && m[0]) return m;
        const Json *inner = json_get(obj, "error"); if (inner && inner != obj) return codex_err_text(inner, fallback);
    }
    return fallback;
}
static void codex_copy_err(char *dst, size_t cap, const char *src) {
    if (!dst || !cap) return;
    if (src && dst != src) snprintf(dst, cap, "%s", src[0] ? src : "codex error");
    else if (!src) snprintf(dst, cap, "codex error");
    trim_ascii(dst);
}
static void codex_mark_dead(CodexRt *rt, const char *reason) {
    if (!rt) return;
    char rbuf[512]; snprintf(rbuf, sizeof(rbuf), "%s", (reason && reason[0]) ? reason : "codex exited unexpectedly");
    trim_ascii(rbuf); bs_proc_close(&rt->proc, 200);
    rt->alive = false; rt->thread_id[0] = rt->active_turn_id[0] = rt->sent_policy[0] = '\0'; rt->policy_dirty = false;
    bs_proc_format_err(&rt->proc, rbuf, rt->err_msg, sizeof(rt->err_msg));
}
static int codex_send(CodexRt *rt, const Buf *payload) {
    return (rt && rt->alive && payload && payload->data) ? bs_proc_write_line(&rt->proc, payload->data, payload->len) : -1;
}
static void codex_emit_kv_start(AgentSession *s, const char *tool, const char *key, const char *val) {
    Buf args; buf_init(&args); buf_push_c(&args, '{'); bs_jkv_str(&args, false, key, val ? val : ""); buf_push_c(&args, '}');
    bs_agent_emit_ev(s, "tool_start", args.data, tool, NULL, true); buf_free(&args);
}
static void codex_reply_approval(CodexRt *rt, AgentSession *s, const Json *id_v, const char *tool,
                                 const char *summary, const char *detail, bool is_net) {
    const char *dec_str = "decline";
    if (s->tctx.mode == MODE_ALWAYS_APPROVE) dec_str = "accept";
    else if (s->tctx.mode == MODE_DONT_ASK || s->tctx.mode == MODE_PLAN || !s->tctx.approve_cb) s->any_declined = true;
    else {
        ApprovalRequest req = { tool, summary, detail, is_net, false };
        ApprovalDecision dec = s->tctx.approve_cb(&req, s->tctx.approve_ctx);
        if (dec == APPROVE_ALWAYS) dec_str = "acceptForSession";
        else if (dec == APPROVE_ONCE) dec_str = "accept";
        else s->any_declined = true;
    }
    Buf resp; buf_init(&resp);
    buf_puts(&resp, "{\"jsonrpc\":\"2.0\",\"id\":"); json_write(&resp, id_v);
    buf_puts(&resp, ",\"result\":{\"decision\":"); bs_jstr(&resp, dec_str); buf_puts(&resp, "}}");
    (void)codex_send(rt, &resp); buf_free(&resp);
}
static void codex_handle_server_req(CodexRt *rt, AgentSession *s, const Json *id_v, const char *method, const Json *params) {
    if (!strcmp(method, "item/commandExecution/requestApproval")) {
        const char *cmd = jobj_str(params, "command", NULL), *rsn = jobj_str(params, "reason", "");
        const Json *net = jobj_get(params, "networkApprovalContext");
        codex_reply_approval(rt, s, id_v, "bash", (cmd && cmd[0]) ? cmd : "command execution", rsn ? rsn : "", net && net->kind != J_NULL);
        return;
    }
    if (!strcmp(method, "item/fileChange/requestApproval")) {
        const char *root = jobj_str(params, "grantRoot", NULL), *rsn = jobj_str(params, "reason", "");
        codex_reply_approval(rt, s, id_v, "file_change", (root && root[0]) ? root : "file change", rsn ? rsn : "", false);
        return;
    }
    Buf resp; buf_init(&resp);
    buf_puts(&resp, "{\"jsonrpc\":\"2.0\",\"id\":"); json_write(&resp, id_v);
    buf_puts(&resp, ",\"error\":{\"code\":-32601,\"message\":\"unsupported client request\"}}");
    (void)codex_send(rt, &resp); buf_free(&resp);
}
static void codex_append_changes(const Json *item, Buf *out) {
    const Json *ch = json_get(item, "changes");
    if (!ch || ch->kind != J_ARR) return;
    for (size_t idx = 0; idx < ch->u.arr.len; idx++) {
        const Json *el = ch->u.arr.items[idx];
        const char *fp = (el && el->kind == J_OBJ) ? json_str(el, "path", NULL) : (el && el->kind == J_STR) ? el->u.str.s : NULL;
        if (!fp || !fp[0]) continue;
        if (out->len) buf_puts(out, ", ");
        buf_puts(out, fp); if (out->len > 512) break;
    }
}
static void codex_handle_item_started(AgentSession *s, const Json *params) {
    const Json *item = jobj_get(params, "item");
    if (!item || item->kind != J_OBJ) return;
    const char *kind = json_str(item, "type", "");
    if (!strcmp(kind, "commandExecution")) codex_emit_kv_start(s, "bash", "command", json_str(item, "command", ""));
    else if (!strcmp(kind, "fileChange")) {
        Buf sum; buf_init(&sum); codex_append_changes(item, &sum);
        codex_emit_kv_start(s, "file_change", "summary", sum.len ? sum.data : "file change"); buf_free(&sum);
    } else if (!strcmp(kind, "mcpToolCall") || !strcmp(kind, "dynamicToolCall")) {
        Buf args; buf_init(&args); const Json *av = json_get(item, "arguments");
        if (av) json_write(&args, av); else buf_puts(&args, "{}");
        bs_agent_emit_ev(s, "tool_start", args.data, json_str(item, "tool", kind), NULL, true); buf_free(&args);
    } else if (!strcmp(kind, "webSearch")) codex_emit_kv_start(s, "web_search", "query", json_str(item, "query", ""));
    else if (!strcmp(kind, "collabAgentToolCall")) codex_emit_kv_start(s, "subagent", "prompt", json_str(item, "prompt", ""));
}
static void codex_handle_item_completed(AgentSession *s, CodexTurn *turn, const Json *params) {
    const Json *item = jobj_get(params, "item");
    if (!item || item->kind != J_OBJ) return;
    const char *kind = json_str(item, "type", ""), *st = json_str(item, "status", "");
    bool ok = strcmp(st, "failed") != 0 && strcmp(st, "declined") != 0;
    if (!strcmp(kind, "agentMessage")) {
        const char *txt = (turn && !turn->saw_text_delta) ? json_str(item, "text", NULL) : NULL;
        if (txt && txt[0]) {
            if (!turn->t_first) turn->t_first = now_mono_ms();
            if (turn->out_final) buf_puts(turn->out_final, txt);
            buf_puts(&turn->asst_text, txt); bs_agent_emit_ev(s, "delta", txt, NULL, NULL, true);
        }
        return;
    }
    if (!strcmp(kind, "commandExecution")) { bs_agent_emit_ev(s, "tool_end", json_str(item, "aggregatedOutput", ""), "bash", NULL, ok); return; }
    Buf out; buf_init(&out);
    if (!strcmp(kind, "fileChange")) {
        codex_append_changes(item, &out);
        if (st[0]) buf_printf(&out, "%s%s%s", out.len ? " (" : "", st, out.len ? ")" : "");
        bs_agent_emit_ev(s, "tool_end", out.data ? out.data : "", "file_change", NULL, ok);
    } else if (!strcmp(kind, "mcpToolCall") || !strcmp(kind, "dynamicToolCall")) {
        const Json *ev = json_get(item, "error"); bool has_err = ev && ev->kind != J_NULL;
        if (has_err) { const char *em = codex_err_text(ev, NULL); if (em) buf_puts(&out, em); else json_write(&out, ev); }
        else { const Json *rv = json_get(item, "result"); if (!rv) rv = json_get(item, "contentItems"); if (rv && rv->kind == J_STR) buf_puts(&out, rv->u.str.s); else if (rv) json_write(&out, rv); }
        bs_agent_emit_ev(s, "tool_end", out.data ? out.data : "", json_str(item, "tool", kind), NULL, strcmp(st, "failed") != 0 && !has_err);
    } else if (!strcmp(kind, "webSearch")) bs_agent_emit_ev(s, "tool_end", json_str(item, "query", ""), "web_search", NULL, strcmp(st, "failed") != 0);
    else if (!strcmp(kind, "collabAgentToolCall")) {
        const Json *rv = json_get(item, "result");
        if (rv && rv->kind == J_STR) buf_puts(&out, rv->u.str.s); else if (rv) json_write(&out, rv); else buf_puts(&out, st[0] ? st : json_str(item, "prompt", ""));
        bs_agent_emit_ev(s, "tool_end", out.data ? out.data : "", "subagent", NULL, ok);
    }
    buf_free(&out);
}
static void codex_handle_notif(CodexRt *rt, AgentSession *s, CodexTurn *turn, const char *method, const Json *params) {
    if (!strcmp(method, "item/agentMessage/delta")) {
        const char *delta = jobj_str(params, "delta", NULL);
        if (turn && delta && delta[0]) {
            if (!turn->t_first) turn->t_first = now_mono_ms();
            if (turn->out_final) buf_puts(turn->out_final, delta);
            buf_puts(&turn->asst_text, delta); turn->saw_text_delta = true;
            bs_agent_emit_ev(s, "delta", delta, NULL, NULL, true);
        }
    } else if (!strcmp(method, "item/reasoning/textDelta") || !strcmp(method, "item/reasoning/summaryTextDelta")) {
        const char *delta = jobj_str(params, "delta", NULL);
        if (turn && delta && delta[0]) {
            if (!turn->t_first) turn->t_first = now_mono_ms();
            buf_puts(&turn->asst_think, delta); bs_agent_emit_ev(s, "thinking", delta, NULL, NULL, true);
        }
    } else if (!strcmp(method, "item/started")) codex_handle_item_started(s, params);
    else if (!strcmp(method, "item/completed")) codex_handle_item_completed(s, turn, params);
    else if (!strcmp(method, "thread/tokenUsage/updated")) {
        const Json *last = jobj_get(jobj_get(params, "tokenUsage"), "last");
        if (!last || last->kind != J_OBJ) return;
        uint64_t in_tok = codex_u64_any(last, "inputTokens", "input_tokens", NULL, NULL);
        uint64_t out_tok = codex_u64_any(last, "outputTokens", "output_tokens", NULL, NULL);
        uint64_t cch_tok = codex_u64_any(last, "cachedInputTokens", "cached_input_tokens", "cachedTokens", "cached_tokens");
        double el = 0.0, ttft = 0.0;
        if (turn) {
            turn->sum_in += in_tok; turn->sum_out += out_tok; turn->sum_cch += cch_tok; turn->saw_usage = true;
            uint64_t now = now_mono_ms();
            if (turn->t_start && now >= turn->t_start) el = (double)(now - turn->t_start);
            if (turn->t_first && turn->t_first >= turn->t_start) ttft = (double)(turn->t_first - turn->t_start);
        }
        bs_harness_apply_usage(s, in_tok, out_tok, cch_tok, ttft, el, false);
    } else if (!strcmp(method, "turn/plan/updated")) {
        const char *exp = jobj_str(params, "explanation", NULL);
        bs_agent_emit_ev(s, "status", (exp && exp[0]) ? exp : "plan updated", NULL, NULL, true);
    } else if (!strcmp(method, "thread/compacted")) bs_agent_emit_ev(s, "status", "context compacted", NULL, NULL, true);
    else if (!strcmp(method, "warning")) bs_agent_emit_ev(s, "status", jobj_str(params, "message", "warning"), NULL, NULL, true);
    else if (!strcmp(method, "error")) {
        const char *em = codex_err_text(params, "codex error");
        codex_copy_err(rt->err_msg, sizeof(rt->err_msg), em);
        if (turn) { codex_copy_err(turn->err_msg, sizeof(turn->err_msg), em); codex_copy_err(turn->last_err, sizeof(turn->last_err), em); turn->emitted_err = true; }
        bs_agent_emit_ev(s, "error", rt->err_msg, NULL, NULL, false);
    } else if (!strcmp(method, "turn/completed") && turn) {
        const Json *tobj = jobj_get(params, "turn"); const char *st = jobj_str(tobj, "status", "");
        turn->turn_done = true;
        if (!strcmp(st, "completed")) { turn->exit_rc = 0; turn->code = LLM_OK; }
        else if (!strcmp(st, "interrupted")) { turn->exit_rc = -1; turn->code = LLM_INTERRUPTED; codex_copy_err(turn->err_msg, sizeof(turn->err_msg), "interrupted"); }
        else {
            turn->exit_rc = -1; turn->code = LLM_PROVIDER_ERROR;
            const char *em = codex_err_text(jobj_get(tobj, "error"), NULL);
            if (!em) em = turn->err_msg[0] ? turn->err_msg : (st[0] ? st : "turn failed");
            if (turn->emitted_err && strcmp(turn->last_err, em) != 0) turn->emitted_err = false;
            codex_copy_err(turn->err_msg, sizeof(turn->err_msg), em);
            codex_copy_err(rt->err_msg, sizeof(rt->err_msg), turn->err_msg);
        }
    }
}
static void codex_handle_frame(CodexRt *rt, AgentSession *s, CodexTurn *turn, const Json *msg) {
    if (!msg || msg->kind != J_OBJ) return;
    const Json *id_v = json_get(msg, "id"); const char *method = json_str(msg, "method", NULL);
    bool has_id = id_v && id_v->kind != J_NULL, has_method = method && method[0];
    if (has_id && has_method) codex_handle_server_req(rt, s, id_v, method, json_get(msg, "params"));
    else if (!has_id && has_method) codex_handle_notif(rt, s, turn, method, json_get(msg, "params"));
}
static int codex_wait_id(CodexRt *rt, AgentSession *s, CodexTurn *turn, uint64_t want_id, int timeout_ms, Arena *a, const Json **out_msg) {
    Buf line; buf_init(&line);
    uint64_t dl = now_mono_ms() + (uint64_t)(timeout_ms > 0 ? timeout_ms : 1000);
    int rc = -1;
    for (;;) {
        uint64_t now = now_mono_ms();
        if (now >= dl) { codex_copy_err(rt->err_msg, sizeof(rt->err_msg), "codex RPC timeout"); break; }
        int step = (int)(dl - now > 50 ? 50 : dl - now);
        int rrc = bs_proc_read_line(&rt->proc, step, s->tctx.cancel_flag, &line);
        if (rrc < 0) { codex_mark_dead(rt, "codex exited unexpectedly"); break; }
        if (rrc == 0) { if (bs_agent_is_cancelled(s)) { rc = -2; break; } continue; }
        arena_reset(a);
        Json *parsed = json_parse(a, line.data, line.len, NULL, 0);
        if (!parsed || parsed->kind != J_OBJ) continue;
        const Json *id_v = json_get(parsed, "id"); const char *method = json_str(parsed, "method", NULL);
        if (id_v && id_v->kind != J_NULL && (!method || !method[0]) && codex_id_eq(id_v, want_id)) { if (out_msg) *out_msg = parsed; rc = 0; break; }
        codex_handle_frame(rt, s, turn, parsed);
    }
    buf_free(&line); return rc;
}
static int codex_rpc_call(CodexRt *rt, AgentSession *s, CodexTurn *turn, uint64_t id, const Buf *req,
                          int to_ms, Arena *a, const Json **out_res, const char *err_fb) {
    if (codex_send(rt, req) != 0) { codex_mark_dead(rt, "codex write failed"); return -1; }
    const Json *resp = NULL; int wrc = codex_wait_id(rt, s, turn, id, to_ms, a, &resp);
    if (wrc != 0) return wrc;
    if (json_get(resp, "error")) { codex_copy_err(rt->err_msg, sizeof(rt->err_msg), codex_err_text(json_get(resp, "error"), err_fb)); return -1; }
    if (out_res) *out_res = json_get(resp, "result");
    return 0;
}
static void codex_shutdown(AgentSession *s) {
    if (!s || !s->harness_rt) return;
    CodexRt *rt = (CodexRt *)s->harness_rt;
    if (rt->alive || rt->proc.pid > 0 || rt->proc.stdin_fd >= 0 || rt->proc.stdout_fd >= 0 || rt->proc.stderr_fd >= 0)
        bs_proc_close(&rt->proc, 200);
    rt->alive = false; free(rt); s->harness_rt = NULL;
}
static const char *codex_eff_model(const AgentSession *s) { return s->effective_model[0] ? s->effective_model : s->model; }
static int codex_ensure_started(AgentSession *s, CodexRt **out_rt) {
    bs_harness_cache_ui(s);
    const char *em = codex_eff_model(s);
    CodexRt *rt = (CodexRt *)s->harness_rt;
    if (!rt) { rt = (CodexRt *)calloc(1, sizeof(*rt)); if (!rt) abort(); rt->proc.stdin_fd = rt->proc.stdout_fd = rt->proc.stderr_fd = -1; s->harness_rt = rt; }
    if (rt->alive && (strcmp(rt->cwd, s->tctx.cwd) || strcmp(rt->provider, s->provider) || strcmp(rt->req_model, em) || s->tctx.sandbox != rt->last_sandbox))
        codex_mark_dead(rt, "restarting codex for config change");
    if (rt->alive && rt->thread_id[0]) { *out_rt = rt; return 0; }
    const HarnessConfig *hc = harness_find(&s->cfg, s->harness);
    char bin[PATH_MAX] = "", hint[PATH_MAX] = "";
    if (!hc || !harness_resolve_cmd(hc, bin, sizeof(bin), hint, sizeof(hint)) || !bin[0]) { codex_copy_err(rt->err_msg, sizeof(rt->err_msg), hint[0] ? hint : "codex binary not found"); return -1; }
    char **argv = (char **)calloc(hc->n_args + 2, sizeof(char *)); if (!argv) abort();
    argv[0] = bin; for (size_t idx = 0; idx < hc->n_args; idx++) argv[1 + idx] = hc->args[idx];
    const char *api_key = !strcmp(s->provider, "openai") ? bs_agent_resolve_key(s, "openai") : NULL;
    char **envp = bs_harness_build_env(s, hc, (api_key && *api_key) ? "OPENAI_API_KEY" : NULL, api_key);
    int sp = bs_proc_spawn(argv, envp, s->tctx.cwd, &rt->proc);
    free(argv); if (envp) bs_free_env(envp);
    if (sp != 0) { codex_copy_err(rt->err_msg, sizeof(rt->err_msg), rt->proc.stderr_tail[0] ? rt->proc.stderr_tail : "failed to spawn codex"); return -1; }
    rt->alive = true; rt->err_msg[0] = '\0';
    Buf req; Arena a; buf_init(&req); arena_init(&a, 8192);
    const Json *res = NULL; uint64_t id_init = codex_next_id(rt);
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"initialize\",\"params\":{\"clientInfo\":{\"name\":\"bscode\",\"title\":\"BS\",\"version\":", (unsigned long long)id_init);
    bs_jstr(&req, BS_VERSION); buf_puts(&req, "}}}");
    if (codex_rpc_call(rt, s, NULL, id_init, &req, CODEX_INIT_TO_MS, &a, NULL, "codex initialize failed") != 0) goto fail;
    buf_clear(&req); buf_puts(&req, "{\"jsonrpc\":\"2.0\",\"method\":\"initialized\",\"params\":{}}");
    if (codex_send(rt, &req) != 0) { codex_mark_dead(rt, "codex initialized write failed"); goto fail; }
    uint64_t id_thr = codex_next_id(rt); const char *pol = codex_policy_str(s->tctx.mode);
    buf_clear(&req);
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"thread/start\",\"params\":{\"cwd\":", (unsigned long long)id_thr);
    bs_jstr(&req, s->tctx.cwd);
    buf_printf(&req, ",\"ephemeral\":%s,\"approvalPolicy\":", s->no_session ? "true" : "false");
    bs_jstr(&req, pol); buf_puts(&req, ",\"sandbox\":"); bs_jstr(&req, codex_sandbox_str(s->tctx.sandbox));
    bool send_model = em[0] && strcmp(s->provider, "openrouter") != 0;
    if (send_model) { buf_puts(&req, ",\"model\":"); bs_jstr(&req, em); }
    buf_puts(&req, "}}");
    if (codex_rpc_call(rt, s, NULL, id_thr, &req, CODEX_THREAD_TO_MS, &a, &res, "codex thread/start failed") != 0) goto fail;
    const char *tid = jobj_str(jobj_get(res, "thread"), "id", NULL);
    if (!tid || !tid[0]) { codex_copy_err(rt->err_msg, sizeof(rt->err_msg), "codex thread/start missing thread.id"); goto fail; }
    snprintf(rt->thread_id, sizeof(rt->thread_id), "%s", tid);
    snprintf(rt->cwd, sizeof(rt->cwd), "%s", s->tctx.cwd);
    snprintf(rt->provider, sizeof(rt->provider), "%s", s->provider);
    snprintf(rt->req_model, sizeof(rt->req_model), "%.159s", em);
    snprintf(rt->sent_policy, sizeof(rt->sent_policy), "%s", pol);
    rt->last_mode = s->tctx.mode; rt->last_sandbox = s->tctx.sandbox; rt->policy_dirty = false;
    const char *rmod = jobj_str(res, "model", NULL);
    snprintf(rt->model, sizeof(rt->model), "%.159s", (rmod && rmod[0]) ? rmod : (send_model ? em : (s->harness[0] ? s->harness : "codex")));
    buf_free(&req); arena_free(&a); *out_rt = rt; return 0;
fail:
    if (rt->alive) codex_mark_dead(rt, rt->err_msg[0] ? rt->err_msg : "codex startup failed");
    buf_free(&req); arena_free(&a); return -1;
}
static void codex_interrupt_turn(CodexRt *rt, AgentSession *s, CodexTurn *turn, Arena *a, Buf *line) {
    if (rt->alive && rt->thread_id[0] && rt->active_turn_id[0]) {
        Buf ireq; buf_init(&ireq);
        buf_printf(&ireq, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"turn/interrupt\",\"params\":{\"threadId\":", (unsigned long long)codex_next_id(rt));
        bs_jstr(&ireq, rt->thread_id); buf_puts(&ireq, ",\"turnId\":"); bs_jstr(&ireq, rt->active_turn_id); buf_puts(&ireq, "}}");
        (void)codex_send(rt, &ireq); buf_free(&ireq);
        uint64_t dl = now_mono_ms() + CODEX_INTERRUPT_MS;
        while (!turn->turn_done) {
            uint64_t now = now_mono_ms(); if (now >= dl) break;
            int rrc = bs_proc_read_line(&rt->proc, (int)(dl - now > 50 ? 50 : dl - now), NULL, line);
            if (rrc < 0) { codex_mark_dead(rt, "codex exited during interrupt"); break; }
            if (rrc == 0) continue;
            arena_reset(a); Json *msg = json_parse(a, line->data, line->len, NULL, 0);
            if (msg) codex_handle_frame(rt, s, turn, msg);
        }
    }
    if (!turn->turn_done && rt->alive) codex_mark_dead(rt, "interrupted");
    turn->code = LLM_INTERRUPTED; turn->exit_rc = -1; codex_copy_err(turn->err_msg, sizeof(turn->err_msg), "interrupted");
}
static int codex_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) { if (out_code) *out_code = LLM_PROVIDER_ERROR; return -1; }
    if (bs_agent_is_cancelled(s)) { if (out_code) *out_code = LLM_INTERRUPTED; return -1; }
    CodexRt *rt = NULL;
    if (codex_ensure_started(s, &rt) != 0) {
        rt = (CodexRt *)s->harness_rt;
        const char *em = (rt && rt->err_msg[0]) ? rt->err_msg : "codex unavailable";
        snprintf(s->last_err, sizeof(s->last_err), "%s", em);
        bs_agent_emit_ev(s, "error", em, NULL, NULL, false);
        if (out_code) *out_code = bs_agent_is_cancelled(s) ? LLM_INTERRUPTED : LLM_PROVIDER_ERROR;
        return -1;
    }
    size_t tn = bs_harness_begin_turn(s, prompt);
    memset(&s->last_stats, 0, sizeof(s->last_stats));
    CodexTurn turn = {0};
    turn.out_final = out_final; turn.t_start = now_mono_ms(); turn.exit_rc = -1; turn.code = LLM_PROVIDER_ERROR;
    buf_init(&turn.asst_text); buf_init(&turn.asst_think);
    Buf req, line; Arena a; buf_init(&req); buf_init(&line); arena_init(&a, 8192);
    uint64_t id_turn = codex_next_id(rt); size_t skipped = 0;
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"turn/start\",\"params\":{\"threadId\":", (unsigned long long)id_turn);
    bs_jstr(&req, rt->thread_id); buf_puts(&req, ",\"input\":[{\"type\":\"text\",\"text\":"); bs_jstr(&req, prompt); buf_push_c(&req, '}');
    for (size_t idx = 0; idx < n_imgs; idx++) {
        if (!imgs || !imgs[idx].b64 || !imgs[idx].b64[0]) continue;
        if (imgs[idx].mime && strncmp(imgs[idx].mime, "image/", 6) != 0) { skipped++; continue; }
        Buf url; buf_init(&url);
        buf_printf(&url, "data:%s;base64,%s", (imgs[idx].mime && imgs[idx].mime[0]) ? imgs[idx].mime : "image/png", imgs[idx].b64);
        buf_puts(&req, ",{\"type\":\"image\",\"url\":"); bs_jstr(&req, url.data); buf_push_c(&req, '}'); buf_free(&url);
    }
    if (skipped) { char sm[128]; snprintf(sm, sizeof(sm), "note: skipped %zu non-image attachment(s) for codex-rpc", skipped); bs_agent_emit_ev(s, "status", sm, NULL, NULL, true); }
    buf_push_c(&req, ']');
    if (codex_valid_effort(s->effort)) { buf_puts(&req, ",\"effort\":"); bs_jstr(&req, s->effort); }
    const char *pol = codex_policy_str(s->tctx.mode);
    bool sent_pol = (rt->policy_dirty || strcmp(pol, rt->sent_policy) != 0);
    if (sent_pol) { buf_puts(&req, ",\"approvalPolicy\":"); bs_jstr(&req, pol); }
    if (s->tctx.cwd[0]) { buf_puts(&req, ",\"cwd\":"); bs_jstr(&req, s->tctx.cwd); }
    buf_puts(&req, "}}");
    rt->active_turn_id[0] = '\0';
    const Json *res = NULL;
    int wrc = codex_rpc_call(rt, s, &turn, id_turn, &req, CODEX_TURN_TO_MS, &a, &res, "codex turn/start failed");
    if (wrc == -2) { codex_interrupt_turn(rt, s, &turn, &a, &line); goto done; }
    if (wrc != 0) { if (rt->alive) codex_mark_dead(rt, rt->err_msg[0] ? rt->err_msg : "codex turn/start timeout"); codex_copy_err(turn.err_msg, sizeof(turn.err_msg), rt->err_msg); goto done; }
    if (sent_pol) { snprintf(rt->sent_policy, sizeof(rt->sent_policy), "%s", pol); rt->policy_dirty = false; }
    const char *tid = jobj_str(jobj_get(res, "turn"), "id", NULL);
    if (tid && tid[0]) snprintf(rt->active_turn_id, sizeof(rt->active_turn_id), "%s", tid);
    while (!turn.turn_done) {
        if (bs_agent_is_cancelled(s)) { codex_interrupt_turn(rt, s, &turn, &a, &line); break; }
        int rrc = bs_proc_read_line(&rt->proc, 50, s->tctx.cancel_flag, &line);
        if (rrc < 0) { codex_mark_dead(rt, "codex exited unexpectedly"); codex_copy_err(turn.err_msg, sizeof(turn.err_msg), rt->err_msg); break; }
        if (rrc == 0) continue;
        arena_reset(&a); Json *msg = json_parse(&a, line.data, line.len, NULL, 0);
        if (msg) codex_handle_frame(rt, s, &turn, msg);
    }
done:
    if (rt) rt->active_turn_id[0] = '\0';
    if (turn.exit_rc != 0 && turn.code != LLM_INTERRUPTED && !turn.emitted_err)
        bs_agent_emit_ev(s, "error", turn.err_msg[0] ? turn.err_msg : llm_error_code_str(turn.code), NULL, NULL, false);
    if (turn.saw_usage || turn.t_first) {
        uint64_t now = now_mono_ms();
        double el = now >= turn.t_start ? (double)(now - turn.t_start) : 0.0;
        double ttft = (turn.t_first && turn.t_first >= turn.t_start) ? (double)(turn.t_first - turn.t_start) : 0.0;
        bs_harness_apply_usage(s, turn.sum_in, turn.sum_out, turn.sum_cch, ttft, el, true);
    }
    bs_harness_end_turn(s, tn, (rt && rt->model[0]) ? rt->model : (s->harness[0] ? s->harness : "codex"),
                        turn.asst_text.data, turn.asst_think.data, turn.exit_rc, turn.code, turn.err_msg);
    if (out_code) *out_code = turn.code;
    buf_free(&turn.asst_text); buf_free(&turn.asst_think); buf_free(&req); buf_free(&line); arena_free(&a);
    return turn.exit_rc;
}
static int codex_compact(AgentSession *s) {
    CodexRt *rt = s ? (CodexRt *)s->harness_rt : NULL;
    if (!rt || !rt->alive || !rt->thread_id[0]) return 0;
    Buf req; Arena a; buf_init(&req); arena_init(&a, 8192);
    uint64_t id_cmp = codex_next_id(rt);
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"thread/compact/start\",\"params\":{\"threadId\":", (unsigned long long)id_cmp);
    bs_jstr(&req, rt->thread_id); buf_puts(&req, "}}");
    const Json *res = NULL;
    int rc = (codex_rpc_call(rt, s, NULL, id_cmp, &req, CODEX_COMPACT_TO_MS, &a, &res, "codex compact failed") == 0 && res) ? 0 : -1;
    if (rc != 0 && rt->err_msg[0]) codex_copy_err(s->last_err, sizeof(s->last_err), rt->err_msg);
    buf_free(&req); arena_free(&a); return rc;
}
static void codex_on_config_change(AgentSession *s) {
    CodexRt *rt = s ? (CodexRt *)s->harness_rt : NULL;
    if (!rt || !rt->alive) return;
    bs_harness_cache_ui(s);
    if (strcmp(rt->cwd, s->tctx.cwd) || strcmp(rt->provider, s->provider) || strcmp(rt->req_model, codex_eff_model(s)) || s->tctx.sandbox != rt->last_sandbox) {
        codex_shutdown(s); return;
    }
    if (s->tctx.mode != rt->last_mode) rt->policy_dirty = true;
    rt->last_mode = s->tctx.mode;
}
const BsHarnessOps bs_harness_codex_ops = { "codex-rpc", HARNESS_PROTO_CODEX_RPC, codex_run_turn, codex_compact, codex_on_config_change, codex_shutdown };