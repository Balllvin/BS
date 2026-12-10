#include "bs_agent.h"

static void build_system_prompt(const AgentSession *s, Buf *out) {
    buf_printf(out, "You are BS (`bscode` %s), a terminal coding agent. Working directory: %s\n"
                    "Be concise, verify edits with real commands/tests, and never fabricate file paths or outputs.\n",
               BS_VERSION, s->tctx.cwd);
    if (s->cfg.harness_mode && !strcmp(s->cfg.harness_mode, "ptc")) {
        buf_puts(out, "\nTool batching (PTC): `run_code` is enabled; batch multi-file reads, searches, and multi-step tool pipelines in a single `run_code` call (`await tools.<name>(...)`) to minimize turns and token usage.\n");
    }
    buf_puts(out, "\nTool usage rules:\n"
                  "- GUI/browser/TUI (`screen`): use `screen` for ALL GUI, browser, and terminal-UI work (strictly background; always call `screen(action=\"close\")` when finished; NEVER run `wtype`, `hyprctl`, or bare GUI windows via `bash`).\n"
                  "- `user_tiles`: strictly forbidden unless the user explicitly asks to view or change their 5 visible workspace tiles.\n"
                  "- Long-running commands: use `bash(background=true)`, `bg_job`, and `timer` instead of blocking foreground waits.\n"
                  "- Conversation history (`chat_search`): use `chat_search` to retrieve exact pre-compaction or previous-session messages and tool outputs.\n");
    if (s->cfg.rules && s->cfg.rules[0]) buf_printf(out, "\nUser rules:\n%s\n", s->cfg.rules);
    if (s->extra_rules && s->extra_rules[0]) buf_printf(out, "\nAdditional instructions:\n%s\n", s->extra_rules);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    if (discover_skills(s->tctx.cwd, s->cfg.agents_skills, &sk, &n_sk) == 0 && n_sk > 0) {
        buf_puts(out, "\nAvailable skills (load via `skill` tool):\n");
        for (size_t i = 0; i < n_sk; i++) buf_printf(out, "- %s: %s\n", sk[i].name, sk[i].description);
        free_skills(sk, n_sk);
    }
}

static bool is_subagent_tool(const char *name) { return name && (!strcmp(name, "subagent") || !strncmp(name, "subagent_", 9)); }
static bool is_ro_tool(const char *name) {
    return name && (!strcmp(name, "read") || !strcmp(name, "glob") ||
                    !strcmp(name, "grep") || !strcmp(name, "list_dir") || !strcmp(name, "chat_search"));
}

static int ptc_bridge_cb(const char *name, const char *args_json, Buf *out, void *ctx);

static int dispatch_tool_unified(AgentSession *s, const char *name, const char *args_json,
                                 Buf *out, bool *out_declined) {
    if (out_declined) *out_declined = false;
    if (!bs_agent_tool_allowed(s, name)) { buf_printf(out, "tool disabled: %s", name); return -1; }
    if (!strncmp(name, "mcp__", 5)) {
        const char *rest = name + 5, *sep = strstr(rest, "__");
        if (sep) {
            for (size_t i = 0; i < s->tctx.n_mcp_tools; i++) {
                if (!strcmp(s->tctx.mcp_tools[i].name, name)) {
                    size_t srv_len = (size_t)(sep - rest), ci = 0;
                    for (size_t k = 0; k < s->cfg.n_mcp_servers && ci < s->tctx.n_mcp_clients; k++) {
                        if (!s->cfg.mcp_servers[k].enabled) continue;
                        if (strlen(s->cfg.mcp_servers[k].name) == srv_len &&
                            !memcmp(s->cfg.mcp_servers[k].name, rest, srv_len))
                            return mcp_call_tool(s->tctx.mcp_clients[ci], sep + 2, args_json, out);
                        ci++;
                    }
                }
            }
        }
        buf_printf(out, "unknown MCP tool: %s", name);
        return -1;
    }
    if (is_subagent_tool(name)) {
        if (s->tctx.subagent_depth >= 3 || s->cfg.max_agents == 1 || !s->cfg.team) {
            buf_puts(out, "subagent delegation disabled at this depth or max_agents=1");
            return -1;
        }
        return bs_agent_run_subagent_one(s, NULL, args_json, out);
    }
    if (!strcmp(name, "run_code")) {
        Arena a; arena_init(&a, 2048);
        Json *v = json_parse(&a, args_json, strlen(args_json), NULL, 0);
        const char *code = json_str(v, "code", "");
        int timeout_ms = (int)json_i64(v, "timeout_ms", 120000);
        if (timeout_ms <= 0) timeout_ms = 120000;
        if (!*code) { arena_free(&a); buf_puts(out, "run_code: missing code"); return -1; }
        if (!s->tctx.ptc_runner) s->tctx.ptc_runner = ptc_start(s->tctx.cwd, ptc_bridge_cb, s);
        int rc = s->tctx.ptc_runner ? ptc_run(s->tctx.ptc_runner, code, timeout_ms, out) : -1;
        if (!s->tctx.ptc_runner) buf_puts(out, "python3 unavailable for run_code");
        arena_free(&a);
        return rc;
    }
    return run_builtin_tool(&s->tctx, name, args_json, out, out_declined);
}

static int ptc_bridge_cb(const char *name, const char *args_json, Buf *out, void *ctx) {
    AgentSession *s = (AgentSession *)ctx;
    bool dec = false;
    int rc = dispatch_tool_unified(s, name, args_json, out, &dec);
    if (dec) s->any_declined = true;
    return rc;
}
static void merge_live_stats(LiveStats *dst, const LiveStats *st) {
    LiveStats prev = *dst;
    *dst = *st;
    if (st->prompt_tokens == 0) {
        dst->prompt_tokens = prev.prompt_tokens;
        dst->cached_tokens = prev.cached_tokens;
        dst->cache_hit_pct = prev.cache_hit_pct;
    }
}
static void on_llm_delta(const char *kind, const char *delta, const LiveStats *st, void *ctx) {
    AgentSession *s = (AgentSession *)ctx;
    if (st && st->has_stats) { merge_live_stats(&s->last_stats, st); bs_agent_emit_ev(s, "stats", NULL, NULL, &s->last_stats, true); }
    if (delta && *delta && (!strcmp(kind, "delta") || !strcmp(kind, "thinking"))) bs_agent_emit_ev(s, kind, delta, NULL, st, true);
}
static void record_assistant_step(AgentSession *s, size_t turn_num, const char *run_model, const ChatResponse *resp) {
    Buf amsg, aev; buf_init(&amsg); buf_init(&aev);
    buf_puts(&amsg, "{\"role\":\"assistant\",\"content\":");
    bs_agent_jstr_q(&amsg, resp->text.data ? resp->text.data : "", resp->text.len);
    if (resp->n_tool_calls > 0 && resp->thinking.len > 0) { buf_puts(&amsg, ",\"reasoning_content\":"); bs_agent_jstr_q(&amsg, resp->thinking.data, resp->thinking.len); }
    if (resp->n_tool_calls > 0) {
        buf_puts(&amsg, ",\"tool_calls\":[");
        for (size_t i = 0; i < resp->n_tool_calls; i++) {
            const char *args = resp->tool_calls[i].arguments ? resp->tool_calls[i].arguments : "{}";
            if (i) buf_push_c(&amsg, ',');
            buf_puts(&amsg, "{\"id\":"); bs_agent_jstr_q(&amsg, resp->tool_calls[i].id, strlen(resp->tool_calls[i].id));
            buf_puts(&amsg, ",\"type\":\"function\",\"function\":{\"name\":"); bs_agent_jstr_q(&amsg, resp->tool_calls[i].name, strlen(resp->tool_calls[i].name));
            buf_puts(&amsg, ",\"arguments\":"); bs_agent_jstr_q(&amsg, args, strlen(args)); buf_puts(&amsg, "}}");
        }
        buf_push_c(&amsg, ']');
    }
    buf_push_c(&amsg, '}'); bs_agent_history_push(s, amsg.data);

    buf_printf(&aev, "{\"turn\":%zu,\"message\":{\"role\":\"assistant\",\"source\":{\"model\":", turn_num);
    bs_agent_jstr_q(&aev, run_model, strlen(run_model)); buf_puts(&aev, "},\"content\":[");
    bool first_blk = true;
    if (resp->thinking.len > 0) {
        buf_puts(&aev, "{\"type\":\"thinking\",\"thinking\":"); bs_agent_jstr_q(&aev, resp->thinking.data, resp->thinking.len);
        buf_push_c(&aev, '}'); first_blk = false;
    }
    if (resp->text.len) {
        if (!first_blk) buf_push_c(&aev, ',');
        buf_puts(&aev, "{\"type\":\"text\",\"text\":"); bs_agent_jstr_q(&aev, resp->text.data, resp->text.len);
        buf_push_c(&aev, '}'); first_blk = false;
    }
    for (size_t i = 0; i < resp->n_tool_calls; i++) {
        const char *args = resp->tool_calls[i].arguments ? resp->tool_calls[i].arguments : "{}";
        if (!first_blk) buf_push_c(&aev, ',');
        first_blk = false;
        buf_puts(&aev, "{\"type\":\"toolCall\",\"id\":"); bs_agent_jstr_q(&aev, resp->tool_calls[i].id, strlen(resp->tool_calls[i].id));
        buf_puts(&aev, ",\"name\":"); bs_agent_jstr_q(&aev, resp->tool_calls[i].name, strlen(resp->tool_calls[i].name));
        buf_puts(&aev, ",\"arguments\":"); bs_agent_jstr_q(&aev, args, strlen(args)); buf_push_c(&aev, '}');
    }
    buf_printf(&aev, "]},\"usage\":{\"inputTokens\":%llu,\"outputTokens\":%llu}}",
               (unsigned long long)resp->stats.prompt_tokens, (unsigned long long)resp->stats.completion_tokens);
    bs_agent_append_session_str(s, "assistant/message", aev.data);
    buf_free(&aev); buf_free(&amsg);
}

static int run_llm_step(AgentSession *s, char *run_prov, size_t pcap, char *run_model, size_t mcap,
                        char *run_base, size_t bcap, char *run_pin, char *run_token,
                        const char *sys_prompt, const char *tools_json, ChatResponse *resp) {
    const ProviderConfig *pc = config_find_provider(&s->cfg, run_prov);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(run_prov);
    if (!s->cached_key_prov || strcmp(s->cached_key_prov, run_prov) != 0) {
        free(s->cached_key_prov); free(s->cached_key_val);
        s->cached_key_prov = bs_strdup(run_prov);
        s->cached_key_val = get_api_key(&s->cfg, run_prov);
    }
    const char *eff_key = (run_pin[0] && run_token[0]) ? run_token : s->cached_key_val;
    int lrc = llm_stream_chat(&s->cfg, run_prov, run_model, run_base, eff_key, api,
                              run_pin[0] ? run_pin : NULL, sys_prompt, s->history, s->n_history,
                              tools_json, s->effort, s->variant, s->tctx.cancel_flag,
                              on_llm_delta, s, resp);
    if (lrc != 0 && (resp->err_code == LLM_RATE_LIMITED || resp->err_code == LLM_DAILY_FREE_LIMIT ||
                     resp->err_code == LLM_PROVIDER_ERROR || resp->err_code == LLM_MODEL_NOT_FOUND)) {
        for (size_t fi = 0; fi < s->cfg.n_fallback_models; fi++) {
            char fp[64], fm[160], fb[512];
            split_model_target(s->cfg.fallback_models[fi], run_prov, fp, sizeof(fp), fm, sizeof(fm));
            base_url_for_provider(&s->cfg, fp, fb, sizeof(fb));
            char *fk = get_api_key(&s->cfg, fp);
            const ProviderConfig *fpc = config_find_provider(&s->cfg, fp);
            const char *fapi = (fpc && fpc->api) ? fpc->api : provider_preset_api(fp);
            chat_response_free(resp);
            lrc = llm_stream_chat(&s->cfg, fp, fm, fb, fk, fapi, NULL, sys_prompt, s->history,
                                  s->n_history, tools_json, s->effort, s->variant,
                                  s->tctx.cancel_flag, on_llm_delta, s, resp);
            free(fk);
            if (lrc == 0) {
                snprintf(run_prov, pcap, "%s", fp); snprintf(run_model, mcap, "%s", fm);
                snprintf(run_base, bcap, "%s", fb); run_pin[0] = '\0'; run_token[0] = '\0';
                break;
            }
        }
    }
    return lrc;
}

static void append_plan_mode_reminder(AgentSession *s, char **user_msg_ptr,
                                      const char *prompt, size_t n_imgs) {
    static const char *k_plan = "PLAN MODE ACTIVE: Read-only exploration only. Do NOT modify files or run mutating commands. Present a concise verified plan.";
    if (!s || s->tctx.mode != MODE_PLAN || s->n_history == 0) return;
    Buf b; buf_init(&b);
    if (n_imgs == 0) {
        Buf full; buf_init(&full);
        buf_printf(&full, "%s\n\n%s", prompt, k_plan);
        buf_puts(&b, "{\"role\":\"user\",\"content\":");
        bs_agent_jstr_q(&b, full.data, full.len); buf_push_c(&b, '}');
        buf_free(&full);
    } else {
        const char *cur = s->history[s->n_history - 1];
        size_t clen = cur ? strlen(cur) : 0;
        if (clen < 2 || cur[clen - 2] != ']' || cur[clen - 1] != '}') { buf_free(&b); return; }
        buf_push(&b, cur, clen - 2);
        buf_puts(&b, ",{\"type\":\"text\",\"text\":");
        bs_agent_jstr_q(&b, k_plan, strlen(k_plan)); buf_puts(&b, "}]}");
    }
    size_t old_len = s->history[s->n_history - 1] ? strlen(s->history[s->n_history - 1]) : 0;
    size_t new_len = b.len;
    s->history_bytes = (s->history_bytes >= old_len) ? (s->history_bytes - old_len + new_len) : new_len;
    free(s->history[s->n_history - 1]);
    s->history[s->n_history - 1] = buf_take(&b, NULL);
    if (user_msg_ptr) *user_msg_ptr = s->history[s->n_history - 1];
}

static void push_tool_result(AgentSession *s, const char *cid, const char *txt, size_t len, bool log_ev) {
    Buf m; buf_init(&m);
    buf_puts(&m, "{\"role\":\"tool\",\"tool_call_id\":"); bs_agent_jstr_q(&m, cid, strlen(cid));
    buf_puts(&m, ",\"content\":"); bs_agent_jstr_q(&m, txt ? txt : "", len); buf_push_c(&m, '}');
    bs_agent_history_push(s, m.data); buf_free(&m);
    if (!log_ev) return;
    Buf e; buf_init(&e);
    buf_puts(&e, "{\"message\":{\"toolCallId\":"); bs_agent_jstr_q(&e, cid, strlen(cid));
    buf_puts(&e, ",\"content\":"); bs_agent_jstr_q(&e, txt ? txt : "", len); buf_puts(&e, "}}");
    bs_agent_append_session_str(s, "tool/result", e.data); buf_free(&e);
}
typedef struct { const ToolCall *tc; ToolContext lctx; Buf *out; int rc; bool declined; } RoTask;
typedef struct { RoTask *tasks; size_t count, next; pthread_mutex_t mu; } RoBatch;
static void *ro_worker(void *vctx) {
    RoBatch *b = (RoBatch *)vctx;
    for (;;) {
        pthread_mutex_lock(&b->mu); size_t idx = b->next++; pthread_mutex_unlock(&b->mu);
        if (idx >= b->count) break;
        RoTask *t = &b->tasks[idx];
        t->rc = run_builtin_tool(&t->lctx, t->tc->name, t->tc->arguments ? t->tc->arguments : "{}", t->out, &t->declined);
    }
    return NULL;
}
static void run_ro_parallel_batch(AgentSession *s, const ChatResponse *resp, size_t start, size_t rlen,
                                  Buf *outs, const char *run_prov, const char *run_model,
                                  char *pending_shot, size_t shot_cap) {
    RoTask *tasks = (RoTask *)calloc(rlen, sizeof(RoTask));
    if (!tasks) abort();
    for (size_t k = 0; k < rlen; k++) {
        const ToolCall *tc = &resp->tool_calls[start + k];
        tasks[k].tc = tc; tasks[k].lctx = s->tctx; tasks[k].lctx.last_screenshot[0] = '\0'; tasks[k].out = &outs[start + k];
        bs_agent_emit_ev(s, "tool_start", tc->arguments, tc->name, NULL, true);
    }
    RoBatch batch = { .tasks = tasks, .count = rlen, .next = 0 };
    pthread_mutex_init(&batch.mu, NULL);
    size_t nw = rlen < 4 ? rlen : 4, spawned = 0; pthread_t ths[4];
    for (size_t w = 0; w < nw; w++) if (pthread_create(&ths[spawned], NULL, ro_worker, &batch) == 0) spawned++;
    if (spawned == 0) ro_worker(&batch); else for (size_t w = 0; w < spawned; w++) pthread_join(ths[w], NULL);
    pthread_mutex_destroy(&batch.mu);
    bool vis = model_supports_vision(&s->cfg, run_prov, run_model);
    for (size_t k = 0; k < rlen; k++) {
        if (tasks[k].declined) s->any_declined = true;
        if (tasks[k].lctx.last_screenshot[0] && !strcmp(tasks[k].tc->name, "read") && vis)
            snprintf(pending_shot, shot_cap, "%s", tasks[k].lctx.last_screenshot);
        bs_agent_emit_ev(s, "tool_end", tasks[k].out->data, tasks[k].tc->name, NULL, tasks[k].rc == 0);
    }
    free(tasks);
}

static void execute_tool_calls(AgentSession *s, const ChatResponse *resp,
                               const char *run_prov, const char *run_model,
                               char *last_call_sig, size_t sig_cap,
                               size_t *rep_count, size_t max_rep,
                               char *pending_shot, size_t shot_cap, bool *rep_nudge_out) {
    s->tctx.session_file = s->session_file;
    s->tctx.history = s->history;
    s->tctx.n_history = s->n_history;

    size_t n = resp->n_tool_calls, n_sub = 0;
    bool *suppressed = (bool *)calloc(n, sizeof(bool));
    Buf *outs = (Buf *)calloc(n, sizeof(Buf));
    size_t *sub_idx = (size_t *)calloc(n, sizeof(size_t));
    SubagentCallReq *sub_reqs = (SubagentCallReq *)calloc(n, sizeof(SubagentCallReq));

    for (size_t i = 0; i < n; i++) {
        buf_init(&outs[i]);
        const ToolCall *tc = &resp->tool_calls[i];
        char sig[512];
        snprintf(sig, sizeof(sig), "%s:%s", tc->name ? tc->name : "", tc->arguments ? tc->arguments : "");
        if (!strcmp(sig, last_call_sig)) {
            if (++(*rep_count) >= max_rep) {
                *rep_count = 0; *rep_nudge_out = true; suppressed[i] = true;
                bs_agent_emit_ev(s, "status", "nudging model past repeated tool call...", tc->name, NULL, true);
                continue;
            }
        } else { snprintf(last_call_sig, sig_cap, "%s", sig); *rep_count = 1; }
        if (is_subagent_tool(tc->name)) {
            if (s->tctx.subagent_depth >= 3 || s->cfg.max_agents == 1 || !s->cfg.team) {
                bs_agent_emit_ev(s, "tool_start", tc->arguments, tc->name, NULL, true);
                buf_puts(&outs[i], "subagent delegation disabled at this depth or max_agents=1");
                bs_agent_emit_ev(s, "tool_end", outs[i].data, tc->name, NULL, false);
            } else {
                sub_idx[n_sub] = i;
                sub_reqs[n_sub].tc_id = tc->id;
                sub_reqs[n_sub].args_json = tc->arguments ? tc->arguments : "{}";
                buf_init(&sub_reqs[n_sub++].out);
            }
        }
    }

    bool no_deny = (!s->cfg.deny_rules || s->cfg.n_deny_rules == 0);
    for (size_t i = 0; i < n; i++) {
        const ToolCall *tc = &resp->tool_calls[i];
        if (suppressed[i] || is_subagent_tool(tc->name)) continue;
        if (no_deny && is_ro_tool(tc->name) && bs_agent_tool_allowed(s, tc->name)) {
            size_t j = i + 1;
            while (j < n && !suppressed[j] && !is_subagent_tool(resp->tool_calls[j].name) &&
                   is_ro_tool(resp->tool_calls[j].name) && bs_agent_tool_allowed(s, resp->tool_calls[j].name)) j++;
            if (j - i >= 2) {
                run_ro_parallel_batch(s, resp, i, j - i, outs, run_prov, run_model, pending_shot, shot_cap);
                i = j - 1;
                continue;
            }
        }
        bs_agent_emit_ev(s, "tool_start", tc->arguments, tc->name, NULL, true);
        bool declined = false;
        int trc = dispatch_tool_unified(s, tc->name, tc->arguments ? tc->arguments : "{}", &outs[i], &declined);
        if (declined) s->any_declined = true;
        if (s->tctx.last_screenshot[0]) {
            if ((!strcmp(tc->name, "screen") || !strcmp(tc->name, "run_code") || !strcmp(tc->name, "read")) &&
                model_supports_vision(&s->cfg, run_prov, run_model))
                snprintf(pending_shot, shot_cap, "%s", s->tctx.last_screenshot);
            s->tctx.last_screenshot[0] = '\0';
        }
        bs_agent_emit_ev(s, "tool_end", outs[i].data, tc->name, NULL, trc == 0);
    }

    if (n_sub > 0) {
        bs_agent_run_subagent_batch(s, sub_reqs, n_sub);
        for (size_t k = 0; k < n_sub; k++) outs[sub_idx[k]] = sub_reqs[k].out;
    }

    static const char *k_rep = "[harness recovery] Repeated identical tool call suppressed; try a different command or fix the issue.";
    for (size_t i = 0; i < n; i++) {
        const char *cid = resp->tool_calls[i].id ? resp->tool_calls[i].id : "";
        if (suppressed[i]) push_tool_result(s, cid, k_rep, strlen(k_rep), false);
        else push_tool_result(s, cid, outs[i].data, outs[i].len, true);
        buf_free(&outs[i]);
    }
    free(suppressed); free(outs); free(sub_idx); free(sub_reqs);
}
int agent_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs,
                   Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) return -1;
    char run_prov[64], run_model[160], run_base[512], run_pin[65], run_token[128];
    snprintf(run_prov, sizeof(run_prov), "%s", s->provider);
    snprintf(run_model, sizeof(run_model), "%s", s->model);
    snprintf(run_base, sizeof(run_base), "%s", s->active_base_url);
    snprintf(run_pin, sizeof(run_pin), "%s", s->active_pin);
    snprintf(run_token, sizeof(run_token), "%s", s->active_token);

    bool has_img = false, has_pdf = false;
    for (size_t i = 0; i < n_imgs; i++) {
        if (imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf")) has_pdf = true; else has_img = true;
    }
    if (has_img && !model_supports_vision(&s->cfg, run_prov, run_model)) {
        if (s->cfg.vision_model && s->cfg.vision_model[0]) {
            split_model_target(s->cfg.vision_model, s->provider, run_prov, sizeof(run_prov), run_model, sizeof(run_model));
            base_url_for_provider(&s->cfg, run_prov, run_base, sizeof(run_base));
            run_pin[0] = run_token[0] = '\0';
        } else {
            if (out_code) *out_code = LLM_NO_IMAGE_INPUT;
            bs_agent_emit_ev(s, "error", "selected model does not support image input", NULL, NULL, false);
            return -1;
        }
    }
    if (has_pdf && !model_supports_pdf(&s->cfg, run_prov, run_model)) {
        if (out_code) *out_code = LLM_NO_IMAGE_INPUT;
        bs_agent_emit_ev(s, "error", "selected model does not support PDF input", NULL, NULL, false);
        return -1;
    }
    size_t turn_num = s->turns + 1;
    Buf ts_ev; buf_init(&ts_ev); buf_printf(&ts_ev, "{\"turn\":%zu}", turn_num);
    bs_agent_append_session_str(s, "turn/start", ts_ev.data); buf_free(&ts_ev);

    char *user_msg_ptr = bs_agent_push_user_turn_msg(s, turn_num, prompt, imgs, n_imgs);
    if (s->tctx.mode == MODE_PLAN) append_plan_mode_reminder(s, &user_msg_ptr, prompt, n_imgs);
    char **transient_imgs = NULL; size_t n_transient_imgs = 0;

    Buf sys, tools_buf; buf_init(&sys); buf_init(&tools_buf);
    build_system_prompt(s, &sys);
    bs_agent_build_tools_array(s, s->cfg.harness_mode && !strcmp(s->cfg.harness_mode, "ptc"),
                               s->tctx.subagent_depth < 3 && s->cfg.max_agents != 1 && s->cfg.team, &tools_buf);

    size_t max_steps = s->cfg.max_steps ? s->cfg.max_steps : 200;
    size_t max_rep = s->cfg.max_repeat_tool_calls ? s->cfg.max_repeat_tool_calls : 5;
    size_t cont_budget = s->cfg.auto_continue, rep_count = 0;
    char last_call_sig[512] = "", final_err[512] = "";
    int exit_rc = 0, consec_errs = 0, step_ext = 0;
    LlmErrorCode final_code = LLM_OK;
    bool compacted_retry = false;
    bs_agent_sanitize_history(s, false);

    for (size_t step = 0; step < max_steps; ) {
        if (s->tctx.cancel_flag && *s->tctx.cancel_flag) {
            final_code = LLM_INTERRUPTED; snprintf(final_err, sizeof(final_err), "interrupted"); exit_rc = -1; break;
        }
        if (s->cfg.compact_threshold > 0) {
            size_t trig = bs_agent_compact_trigger_tokens(s, context_window_for(&s->cfg, run_prov, run_model));
            if (trig > 0 && bs_agent_current_tokens(s) >= trig) agent_compact(s);
        }

        ChatResponse resp;
        int lrc = run_llm_step(s, run_prov, sizeof(run_prov), run_model, sizeof(run_model),
                               run_base, sizeof(run_base), run_pin, run_token,
                               sys.data, tools_buf.data, &resp);
        if (lrc != 0 || resp.err_code != LLM_OK) {
            final_code = resp.err_code != LLM_OK ? resp.err_code : LLM_PROVIDER_ERROR;
            snprintf(final_err, sizeof(final_err), "%s", resp.err_msg[0] ? resp.err_msg : llm_error_code_str(final_code));
            chat_response_free(&resp);
            if (final_code == LLM_INTERRUPTED) { exit_rc = -1; break; }
            if (bs_agent_recover_llm_error(s, &final_code, final_err, sizeof(final_err),
                                           ++consec_errs, &compacted_retry)) continue;
            if (final_code != LLM_INTERRUPTED) bs_agent_emit_ev(s, "error", final_err, NULL, NULL, false);
            exit_rc = -1; break;
        }
        consec_errs = 0;
        s->total_in += resp.stats.prompt_tokens;
        s->total_out += resp.stats.completion_tokens;
        s->total_decode_tok += (double)resp.stats.completion_tokens;
        if (resp.stats.decode_tok_s > 0.0) s->total_decode_s += (double)resp.stats.completion_tokens / resp.stats.decode_tok_s;
        if (s->total_decode_s > 0.0) s->avg_tok_s = s->total_decode_tok / s->total_decode_s;
        if (resp.stats.has_stats) merge_live_stats(&s->last_stats, &resp.stats);
        bs_agent_emit_ev(s, "stats", NULL, NULL, &s->last_stats, true);
        record_assistant_step(s, turn_num, run_model, &resp);

        if (resp.n_tool_calls == 0) {
            if (out_final && resp.text.len) buf_push(out_final, resp.text.data, resp.text.len);
            if (!strcmp(resp.finish_reason, "length") && cont_budget > 0) {
                cont_budget--; chat_response_free(&resp);
                bs_agent_history_push(s, "{\"role\":\"user\",\"content\":\"Continue.\"}");
                compacted_retry = false; step++; continue;
            }
            chat_response_free(&resp); exit_rc = 0; break;
        }

        bool rep_nudge = false;
        char pending_shot[PATH_MAX] = "";
        execute_tool_calls(s, &resp, run_prov, run_model, last_call_sig, sizeof(last_call_sig),
                           &rep_count, max_rep, pending_shot, sizeof(pending_shot), &rep_nudge);
        chat_response_free(&resp);
        if (rep_nudge) {
            bs_agent_push_recovery_msg(s, "repeated identical tool call loop detected; use a different approach or fix the underlying issue.");
            step++; continue;
        }
        if (pending_shot[0]) {
            ImageAttachment ss; char serr[256];
            if (load_image_attachment(pending_shot, &ss, serr, sizeof(serr)) == 0) {
                Buf vmsg; buf_init(&vmsg);
                buf_printf(&vmsg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[screen screenshot attached]\"},{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:%s;base64,%s\"}}]}",
                           ss.mime, ss.b64);
                bs_agent_history_push(s, vmsg.data); buf_free(&vmsg);
                char **np = (char **)realloc(transient_imgs, (n_transient_imgs + 1) * sizeof(char *));
                if (np) { transient_imgs = np; transient_imgs[n_transient_imgs++] = s->history[s->n_history - 1]; }
                image_attachment_free(&ss);
            }
        }
        compacted_retry = false; step++;
        if (step >= max_steps) {
            if (step_ext < 3) {
                step_ext++; max_steps += 40; agent_compact(s);
                bs_agent_push_recovery_msg(s, "step budget reached; history compacted and budget extended so you can finish cleanly.");
                bs_agent_emit_ev(s, "status", "compacted & extending step budget...", NULL, NULL, true);
                continue;
            }
            final_code = LLM_MAX_STEPS; snprintf(final_err, sizeof(final_err), "max_steps reached");
            bs_agent_emit_ev(s, "error", final_err, NULL, NULL, false);
            exit_rc = -1;
        }
    }
    bs_agent_evict_turn_blobs(s, prompt, user_msg_ptr, n_imgs, transient_imgs, n_transient_imgs);
    s->turns++;
    Buf te_ev; buf_init(&te_ev);
    if (exit_rc == 0) buf_printf(&te_ev, "{\"turn\":%zu,\"reason\":{\"kind\":\"completed\"}}", turn_num);
    else {
        const char *cs = llm_error_code_str(final_code), *ms = final_err[0] ? final_err : cs;
        buf_printf(&te_ev, "{\"turn\":%zu,\"reason\":{\"kind\":\"error\",\"code\":", turn_num);
        bs_agent_jstr_q(&te_ev, cs, strlen(cs)); buf_puts(&te_ev, ",\"message\":");
        bs_agent_jstr_q(&te_ev, ms, strlen(ms)); buf_puts(&te_ev, "}}");
    }
    bs_agent_append_session_str(s, "turn/end", te_ev.data);
    buf_free(&te_ev); buf_free(&sys); buf_free(&tools_buf);
    if (out_code) *out_code = final_code;
    return exit_rc;
}
