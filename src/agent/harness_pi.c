#include "bs_agent.h"

typedef struct {
    BsProc proc;
    bool alive, model_dirty, use_bridge;
    uint64_t req_seq;
    char temp_agent_dir[PATH_MAX], active_provider[64], active_model[160];
    char active_effort[32], active_cwd[PATH_MAX], active_harness[64];
} PiRt;

static const char *const k_pi_links[] = { "auth.json", "settings.json", "extensions", "skills", "themes", "AGENTS.md" };

static bool pi_norm_thinking(const char *raw, char *out, size_t cap) {
    if (!out || !cap) return false;
    out[0] = '\0';
    if (!raw || !*raw) return false;
    char lo[32]; bs_cfg_lower_trim(raw, lo, sizeof(lo));
    static const char *const k_lvl[] = { "off", "minimal", "low", "medium", "high", "xhigh", "max" };
    for (size_t i = 0; i < sizeof(k_lvl) / sizeof(k_lvl[0]); i++)
        if (!strcmp(lo, k_lvl[i])) { snprintf(out, cap, "%s", k_lvl[i]); return true; }
    return false;
}
static bool pi_argv_has(char *const *argv, size_t n, const char *flag) {
    size_t fl = strlen(flag);
    for (size_t i = 0; i < n; i++)
        if (!strcmp(argv[i], flag) || (!strncmp(argv[i], flag, fl) && argv[i][fl] == '=')) return true;
    return false;
}
static void pi_cleanup_temp_dir(PiRt *rt) {
    if (!rt || !rt->temp_agent_dir[0]) return;
    char p[PATH_MAX];
    if (bs_path_join2(p, sizeof(p), rt->temp_agent_dir, "models.json")) (void)unlink(p);
    for (size_t i = 0; i < sizeof(k_pi_links) / sizeof(k_pi_links[0]); i++)
        if (bs_path_join2(p, sizeof(p), rt->temp_agent_dir, k_pi_links[i])) (void)unlink(p);
    (void)rmdir(rt->temp_agent_dir);
    rt->temp_agent_dir[0] = '\0';
}
static void pi_close_proc(PiRt *rt, int grace_ms) { if (rt) { bs_proc_close(&rt->proc, grace_ms); rt->alive = false; rt->use_bridge = false; pi_cleanup_temp_dir(rt); } }
static void pi_shutdown(AgentSession *s) { if (!s || !s->harness_rt) return; PiRt *rt = (PiRt *)s->harness_rt; pi_close_proc(rt, 200); free(rt); s->harness_rt = NULL; }
static bool pi_model_in_provider(const ProviderConfig *pc, const char *id) { for (size_t i = 0; pc && id && *id && i < pc->n_models; i++) if (pc->models[i] && !strcmp(pc->models[i], id)) return true; return false; }
static const char *pi_eff_model(const AgentSession *s) { return s->effective_model[0] ? s->effective_model : s->model; }
static void pi_resolve_wire_model(const AgentSession *s, char *out, size_t cap) {
    const char *em = pi_eff_model(s);
    out[0] = '\0'; if (!em[0]) return;
    if (strcmp(s->provider, "openrouter") && resolve_local_wire_model(&s->cfg, s->provider, em, out, cap) && out[0]) return;
    snprintf(out, cap, "%s", em);
}
static void pi_on_config_change(AgentSession *s) {
    PiRt *rt = s ? (PiRt *)s->harness_rt : NULL; if (!rt || !rt->alive) return;
    if (strcmp(rt->active_provider, s->provider) || strcmp(rt->active_cwd, s->tctx.cwd) || strcmp(rt->active_harness, s->harness)) { pi_shutdown(s); return; }
    if (strcmp(rt->active_model, pi_eff_model(s)) || strcmp(rt->active_effort, s->effort)) rt->model_dirty = true;
}
static const char *pi_api_kind(const AgentSession *s, const ProviderConfig *pc) {
    const char *raw = (pc && pc->api && *pc->api) ? pc->api : provider_preset_api(s->provider);
    if (raw && strstr(raw, "anthropic")) return "anthropic-messages";
    if (raw && strstr(raw, "responses")) return "openai-responses";
    return "openai-completions";
}
static void pi_append_model_entry(Buf *jb, const AgentSession *s, const char *mid, bool *first) {
    if (!mid || !*mid) return;
    size_t ctx_w = context_window_for(&s->cfg, s->provider, mid); if (!ctx_w) ctx_w = 131072;
    size_t max_t = max_tokens_for(&s->cfg, s->provider, mid); if (!max_t) max_t = 16384;
    if (max_t > ctx_w) max_t = ctx_w;
    bool vision = model_supports_vision(&s->cfg, s->provider, mid);
    if (!*first) buf_push_c(jb, ',');
    *first = false;
    buf_puts(jb, "{\"id\":"); bs_jstr(jb, mid); buf_puts(jb, ",\"name\":"); bs_jstr(jb, mid);
    buf_printf(jb, ",\"reasoning\":true,\"input\":%s,\"contextWindow\":%zu,\"maxTokens\":%zu",
               vision ? "[\"text\",\"image\"]" : "[\"text\"]", ctx_w, max_t);
    buf_puts(jb, ",\"cost\":{\"input\":0,\"output\":0,\"cacheRead\":0,\"cacheWrite\":0}}");
}
static int pi_write_models_bridge(const AgentSession *s, const ProviderConfig *pc, const char *base_url,
                                  const char *wire_id, const char *env_k, bool has_key, PiRt *rt) {
    char tmpl[] = "/tmp/bscode-pi-XXXXXX";
    if (!mkdtemp(tmpl)) return -1;
    snprintf(rt->temp_agent_dir, sizeof(rt->temp_agent_dir), "%s", tmpl);
    BsPaths bp; bs_paths_get(&bp); char pi_dir[PATH_MAX];
    if (bp.home[0] && bs_path_join2(pi_dir, sizeof(pi_dir), bp.home, ".pi/agent")) {
        for (size_t i = 0; i < sizeof(k_pi_links) / sizeof(k_pi_links[0]); i++) {
            char src[PATH_MAX], dst[PATH_MAX]; struct stat st;
            if (bs_path_join2(src, sizeof(src), pi_dir, k_pi_links[i]) &&
                bs_path_join2(dst, sizeof(dst), rt->temp_agent_dir, k_pi_links[i]) &&
                stat(src, &st) == 0) (void)symlink(src, dst);
        }
    }
    Buf jb; buf_init(&jb);
    buf_puts(&jb, "{\"providers\":{"); bs_jstr(&jb, s->provider);
    buf_puts(&jb, ":{\"baseUrl\":"); bs_jstr(&jb, base_url);
    buf_puts(&jb, ",\"api\":"); bs_jstr(&jb, pi_api_kind(s, pc));
    buf_puts(&jb, ",\"apiKey\":");
    if (has_key && env_k && *env_k) {
        buf_puts(&jb, "\"$"); json_escape_append(&jb, env_k, strlen(env_k)); buf_puts(&jb, "\",\"authHeader\":true");
    } else bs_jstr(&jb, "none");
    if ((pc && pc->n_headers) || s->active_token[0]) {
        buf_puts(&jb, ",\"headers\":{"); bool fh = true;
        for (size_t i = 0; pc && i < pc->n_headers; i++) {
            if (!pc->headers[i].name || !pc->headers[i].value) continue;
            if (s->active_token[0] && !strcasecmp(pc->headers[i].name, "authorization")) continue;
            bs_jkv_str(&jb, !fh, pc->headers[i].name, pc->headers[i].value); fh = false;
        }
        if (s->active_token[0]) {
            Buf auth; buf_init(&auth); buf_printf(&auth, "Bearer %s", s->active_token);
            bs_jkv_str(&jb, !fh, "Authorization", auth.data); buf_free(&auth);
        }
        buf_push_c(&jb, '}');
    }
    buf_puts(&jb, ",\"models\":["); bool fm = true;
    pi_append_model_entry(&jb, s, wire_id, &fm);
    if (s->model[0] && strcmp(s->model, wire_id) != 0) pi_append_model_entry(&jb, s, s->model, &fm);
    for (size_t i = 0; pc && i < pc->n_models; i++)
        if (pc->models[i] && strcmp(pc->models[i], wire_id) != 0 && strcmp(pc->models[i], s->model) != 0) pi_append_model_entry(&jb, s, pc->models[i], &fm);
    buf_puts(&jb, "]}}}");
    char mpath[PATH_MAX];
    int rc = bs_path_join2(mpath, sizeof(mpath), rt->temp_agent_dir, "models.json")
             ? write_atomic(mpath, jb.data, jb.len, 0600) : -1;
    buf_free(&jb);
    if (rc != 0) pi_cleanup_temp_dir(rt);
    return rc;
}
static int pi_spawn(AgentSession *s, PiRt *rt, char *err_buf, size_t err_cap) {
    pi_close_proc(rt, 200);
    const HarnessConfig *hc = harness_find(&s->cfg, s->harness);
    char bin[PATH_MAX] = "", hint[PATH_MAX] = "";
    if (!harness_resolve_cmd(hc, bin, sizeof(bin), hint, sizeof(hint))) {
        snprintf(err_buf, err_cap, "harness '%s' unavailable: %s", s->harness, hint[0] ? hint : "not found");
        return -1;
    }
    const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
    const char *api_key = bs_agent_resolve_key(s, s->provider);
    bool has_key = (api_key && *api_key), is_or = !strcmp(s->provider, "openrouter");
    const char *env_k = is_or ? "OPENROUTER_API_KEY"
                      : (pc && pc->key_env && *pc->key_env) ? pc->key_env
                      : provider_preset_env(s->provider);
    if (!env_k && has_key) env_k = "BS_PI_API_KEY";

    char base_url[512] = "", wire_id[160] = "";
    if (!is_or) {
        if (pc && pc->base_url && *pc->base_url && !strstr(pc->base_url, "openrouter.ai"))
            snprintf(base_url, sizeof(base_url), "%s", s->active_base_url[0] ? s->active_base_url : pc->base_url);
        else if (s->active_base_url[0] && bs_route_uses_local_slot(&s->cfg, s->provider, s->active_base_url))
            snprintf(base_url, sizeof(base_url), "%s", s->active_base_url);
    }
    pi_resolve_wire_model(s, wire_id, sizeof(wire_id));
    bool use_bridge = (!is_or && base_url[0] && wire_id[0]);
    if (use_bridge && s->active_pin[0])
        bs_agent_emit_ev(s, "status", "note: pi-rpc cannot enforce pinned peerd TLS certificates directly", NULL, NULL, false);
    if (use_bridge && pi_write_models_bridge(s, pc, base_url, wire_id, env_k, has_key, rt) != 0) {
        snprintf(err_buf, err_cap, "failed to create pi provider config bridge"); return -1;
    }
    size_t argv_cap = (hc ? hc->n_args : 0) + 20, na = 0; char **argv = (char **)calloc(argv_cap, sizeof(char *)), sess_dir[PATH_MAX] = "", ext_buf[PATH_MAX] = ""; if (!argv) abort();
    argv[na++] = bin;
    if (hc && hc->builtin && hc->name && !strcmp(hc->name, "oppi")) {
        size_t bl = strlen(bin); bool is_oppi = !strcmp(bin, "oppi") || (bl >= 5 && !strcmp(bin + bl - 5, "/oppi"));
        argv[na++] = "--mode"; argv[na++] = "rpc";
        if (!is_oppi && harness_resolve_oppi_ext(ext_buf, sizeof(ext_buf)) && ext_buf[0]) { argv[na++] = "-e"; argv[na++] = ext_buf; }
    } else if (!hc || !hc->n_args) {
        argv[na++] = "--mode"; argv[na++] = "rpc";
    } else {
        for (size_t i = 0; i < hc->n_args; i++) argv[na++] = hc->args[i];
        if (!pi_argv_has(argv, na, "--mode")) { argv[na++] = "--mode"; argv[na++] = "rpc"; }
    }
    if (s->no_session && !pi_argv_has(argv, na, "--no-session")) argv[na++] = "--no-session";
    else if (use_bridge && !pi_argv_has(argv, na, "--session-dir")) {
        BsPaths bp; bs_paths_get(&bp); struct stat st;
        if (!(bp.home[0] && bs_path_join2(sess_dir, sizeof(sess_dir), bp.home, ".pi/agent/sessions") && stat(sess_dir, &st) == 0))
            { bs_cfg_path_join(sess_dir, sizeof(sess_dir), bp.bs_home, "cache/pi-sessions"); (void)ensure_dir_p(sess_dir, 0700); }
        if (sess_dir[0]) { argv[na++] = "--session-dir"; argv[na++] = sess_dir; }
    }
    if (s->cfg.no_mcp && !pi_argv_has(argv, na, "--no-mcp")) argv[na++] = "--no-mcp";
    char think_lvl[32] = "";
    if (pi_norm_thinking(s->effort, think_lvl, sizeof(think_lvl)) && !pi_argv_has(argv, na, "--thinking")) {
        argv[na++] = "--thinking"; argv[na++] = think_lvl;
    }
    if (use_bridge) {
        argv[na++] = "--agent-dir"; argv[na++] = rt->temp_agent_dir;
        argv[na++] = "--provider";  argv[na++] = s->provider;
        argv[na++] = "--model";     argv[na++] = wire_id;
    } else if (is_or && has_key && pi_eff_model(s)[0]) {
        argv[na++] = "--provider"; argv[na++] = "openrouter"; argv[na++] = "--model"; argv[na++] = (char *)pi_eff_model(s);
    }
    argv[na] = NULL;

    char **envp = bs_harness_build_env(s, hc, env_k, has_key ? api_key : NULL);
    int rc = bs_proc_spawn(argv, envp, s->tctx.cwd[0] ? s->tctx.cwd : NULL, &rt->proc);
    free(argv); bs_free_env(envp);
    if (rc != 0) {
        snprintf(err_buf, err_cap, "failed to spawn %s: %s", bin, rt->proc.stderr_tail[0] ? rt->proc.stderr_tail : strerror(errno));
        pi_cleanup_temp_dir(rt); return -1;
    }
    rt->alive = true; rt->model_dirty = false; rt->use_bridge = use_bridge;
    snprintf(rt->active_provider, sizeof(rt->active_provider), "%s", s->provider);
    snprintf(rt->active_model, sizeof(rt->active_model), "%s", pi_eff_model(s));
    snprintf(rt->active_effort, sizeof(rt->active_effort), "%s", s->effort);
    snprintf(rt->active_cwd, sizeof(rt->active_cwd), "%s", s->tctx.cwd);
    snprintf(rt->active_harness, sizeof(rt->active_harness), "%s", s->harness);
    return 0;
}
static bool pi_extract_usage(const Json *obj, uint64_t *in_t, uint64_t *out_t, uint64_t *cch_t) {
    const Json *u = (obj && obj->kind == J_OBJ) ? json_get(obj, "usage") : NULL;
    if (!u || u->kind != J_OBJ) return false;
    int64_t vi = json_i64(u, "input", 0), vo = json_i64(u, "output", 0), vc = json_i64(u, "cacheRead", 0);
    *in_t = vi > 0 ? (uint64_t)vi : 0; *out_t = vo > 0 ? (uint64_t)vo : 0; *cch_t = vc > 0 ? (uint64_t)vc : 0;
    return (*in_t || *out_t || *cch_t);
}
static bool pi_word_has(const char *s, size_t n, const char *w, size_t wl) { const char *m = bs_memmem_ci(s, n, w, wl); return m && (m == s || !isalpha((unsigned char)m[-1])) && (m + wl == s + n || !isalpha((unsigned char)m[wl])); }
static const char *pi_pick_option(const Json *opts, bool prefer_allow) {
    if (!opts || opts->kind != J_ARR || !opts->u.arr.len) return NULL;
    const char *first = NULL;
    for (size_t i = 0; i < opts->u.arr.len; i++) {
        const Json *it = opts->u.arr.items[i];
        if (!it || it->kind != J_STR || !it->u.str.s) continue;
        const char *s = it->u.str.s; size_t n = it->u.str.len;
        if (!first) first = s;
        if (!prefer_allow || bs_fast_memmem_ci(s, n, "disallow", 8) || bs_fast_memmem_ci(s, n, "deny", 4) ||
            bs_fast_memmem_ci(s, n, "reject", 6) || bs_fast_memmem_ci(s, n, "cancel", 6) || bs_fast_memmem_ci(s, n, "decline", 7) ||
            bs_fast_memmem_ci(s, n, "never", 5) || bs_fast_memmem_ci(s, n, "don't", 5) || bs_fast_memmem_ci(s, n, "do not", 6)) continue;
        if (pi_word_has(s, n, "allow", 5) || pi_word_has(s, n, "yes", 3)) return s;
    }
    return prefer_allow ? NULL : first;
}
static void pi_handle_ui_req(AgentSession *s, PiRt *rt, const Json *ev) {
    const char *id = json_str(ev, "id", NULL), *method = json_str(ev, "method", "");
    const char *title = json_str(ev, "title", "pi"), *msg = json_str(ev, "message", "");
    if (!strcmp(method, "notify") || !strcmp(method, "setStatus")) {
        const char *stx = json_str(ev, "statusText", msg);
        bs_agent_emit_ev(s, "status", (stx && *stx) ? stx : title, NULL, NULL, true); return;
    }
    if (!id || !*id) return;
    Buf resp; buf_init(&resp);
    buf_puts(&resp, "{\"type\":\"extension_ui_response\",\"id\":"); bs_jstr(&resp, id);
    if (!strcmp(method, "confirm")) {
        if (s->tctx.mode == MODE_ALWAYS_APPROVE) buf_puts(&resp, ",\"confirmed\":true");
        else if (s->tctx.mode == MODE_DONT_ASK) { s->any_declined = true; buf_puts(&resp, ",\"confirmed\":false"); }
        else if (s->tctx.approve_cb) {
            ApprovalRequest req = { "pi", title, msg, false, false };
            bool ok = s->tctx.approve_cb(&req, s->tctx.approve_ctx) != APPROVE_DENY;
            if (!ok) s->any_declined = true;
            buf_printf(&resp, ",\"confirmed\":%s", ok ? "true" : "false");
        } else buf_puts(&resp, ",\"cancelled\":true");
    } else if (!strcmp(method, "select")) {
        const Json *opts = json_get(ev, "options");
        const char *allow_opt = pi_pick_option(opts, true);
        if (s->tctx.mode == MODE_ALWAYS_APPROVE && allow_opt) {
            buf_puts(&resp, ",\"value\":"); bs_jstr(&resp, allow_opt);
        } else if (s->tctx.mode == MODE_DONT_ASK) {
            s->any_declined = true; buf_puts(&resp, ",\"cancelled\":true");
        } else if (s->tctx.approve_cb && allow_opt) {
            Buf joined; buf_init(&joined); const char *det = msg;
            if (!det || !*det) {
                for (size_t i = 0; i < opts->u.arr.len; i++) {
                    if (opts->u.arr.items[i]->kind != J_STR) continue;
                    if (joined.len) buf_puts(&joined, ", ");
                    buf_puts(&joined, opts->u.arr.items[i]->u.str.s);
                }
                det = joined.data ? joined.data : "";
            }
            ApprovalRequest req = { "pi", title, det, false, false };
            ApprovalDecision dec = s->tctx.approve_cb(&req, s->tctx.approve_ctx);
            buf_free(&joined);
            if (dec == APPROVE_DENY) { s->any_declined = true; buf_puts(&resp, ",\"cancelled\":true"); }
            else { buf_puts(&resp, ",\"value\":"); bs_jstr(&resp, allow_opt); }
        } else buf_puts(&resp, ",\"cancelled\":true");
    } else buf_puts(&resp, ",\"cancelled\":true");
    buf_push_c(&resp, '}');
    (void)bs_proc_write_line(&rt->proc, resp.data, resp.len);
    buf_free(&resp);
}
static bool pi_handle_status_event(AgentSession *s, PiRt *rt, const char *tp, const Json *ev) {
    if (!strcmp(tp, "compaction_start")) bs_agent_emit_ev(s, "status", "compacting context...", NULL, NULL, true);
    else if (!strcmp(tp, "compaction_end")) {
        const char *em = json_str(ev, "errorMessage", NULL); bool ab = json_bool(ev, "aborted", false);
        bs_agent_emit_ev(s, "status", (em && *em) ? em : (ab ? "compaction aborted" : "compaction complete"), NULL, NULL, !(ab || (em && *em)));
    } else if (!strcmp(tp, "auto_retry_start")) {
        int64_t att = json_i64(ev, "attempt", 0); const char *em = json_str(ev, "errorMessage", ""); char mb[256];
        if (att > 0) snprintf(mb, sizeof(mb), "retrying (%lld): %s", (long long)att, em);
        else snprintf(mb, sizeof(mb), "retrying: %s", em);
        bs_agent_emit_ev(s, "status", mb, NULL, NULL, false);
    } else if (!strcmp(tp, "auto_retry_end")) {
        if (!json_bool(ev, "success", true))
            bs_agent_emit_ev(s, "status", json_str(ev, "finalError", json_str(ev, "errorMessage", "retry failed")), NULL, NULL, false);
    } else if (!strcmp(tp, "extension_ui_request")) pi_handle_ui_req(s, rt, ev);
    else return false;
    return true;
}
static int pi_wait_response(AgentSession *s, PiRt *rt, const char *req_id, int timeout_ms, char *err_buf, size_t err_cap) {
    uint64_t dl = now_mono_ms() + (uint64_t)timeout_ms;
    Buf line; buf_init(&line); Arena a; arena_init(&a, 4096); int res = -1;
    for (;;) {
        uint64_t now = now_mono_ms();
        if (now >= dl) { snprintf(err_buf, err_cap, "timeout waiting for pi response"); break; }
        int rem = (int)(dl - now); if (rem > 50) rem = 50;
        int rc = bs_proc_read_line(&rt->proc, rem, s->tctx.cancel_flag, &line);
        if (rc < 0) { bs_proc_format_err(&rt->proc, "pi process exited unexpectedly", err_buf, err_cap); pi_close_proc(rt, 200); break; }
        if (rc == 0) { if (bs_agent_is_cancelled(s)) { snprintf(err_buf, err_cap, "interrupted"); break; } continue; }
        arena_reset(&a);
        Json *ev = json_parse(&a, line.data, line.len, NULL, 0);
        if (!ev || ev->kind != J_OBJ) continue;
        const char *tp = json_str(ev, "type", "");
        if (!strcmp(tp, "response") && !strcmp(json_str(ev, "id", ""), req_id)) {
            if (json_bool(ev, "success", false)) res = 0;
            else snprintf(err_buf, err_cap, "%s", json_str(ev, "error", "request failed"));
            break;
        }
        (void)pi_handle_status_event(s, rt, tp, ev);
    }
    arena_free(&a); buf_free(&line); return res;
}
static int pi_send_rpc(AgentSession *s, PiRt *rt, const char *id, const Buf *cmd, int timeout_ms, char *err, size_t err_cap) {
    if (err && err_cap) err[0] = '\0';
    if (bs_proc_write_line(&rt->proc, cmd->data, cmd->len) != 0) { pi_close_proc(rt, 200); return -1; }
    int rc = pi_wait_response(s, rt, id, timeout_ms, err, err_cap);
    if (rc != 0 && err && err[0]) bs_agent_emit_ev(s, "status", err, NULL, NULL, false);
    return rc;
}
static void pi_sync_dirty_cfg(AgentSession *s, PiRt *rt) {
    char id[32], err[256]; Buf cmd; buf_init(&cmd);
    const char *em = pi_eff_model(s);
    if (rt->alive && strcmp(rt->active_model, em) && em[0]) {
        char wire[160] = ""; pi_resolve_wire_model(s, wire, sizeof(wire));
        const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
        if (rt->use_bridge && !pi_model_in_provider(pc, wire)) { pi_close_proc(rt, 200); buf_free(&cmd); return; }
        snprintf(id, sizeof(id), "bs-%llu", (unsigned long long)(++rt->req_seq));
        buf_clear(&cmd); buf_puts(&cmd, "{\"id\":"); bs_jstr(&cmd, id);
        buf_puts(&cmd, ",\"type\":\"set_model\",\"provider\":"); bs_jstr(&cmd, s->provider);
        buf_puts(&cmd, ",\"modelId\":"); bs_jstr(&cmd, wire); buf_push_c(&cmd, '}');
        if (pi_send_rpc(s, rt, id, &cmd, 5000, err, sizeof(err)) == 0)
            snprintf(rt->active_model, sizeof(rt->active_model), "%s", em);
        else { pi_close_proc(rt, 200); buf_free(&cmd); return; }
    }
    if (rt->alive && strcmp(rt->active_effort, s->effort)) {
        char lvl[32] = "";
        if (pi_norm_thinking(s->effort, lvl, sizeof(lvl))) {
            snprintf(id, sizeof(id), "bs-%llu", (unsigned long long)(++rt->req_seq));
            buf_clear(&cmd); buf_puts(&cmd, "{\"id\":"); bs_jstr(&cmd, id);
            buf_puts(&cmd, ",\"type\":\"set_thinking_level\",\"level\":"); bs_jstr(&cmd, lvl); buf_push_c(&cmd, '}');
            if (pi_send_rpc(s, rt, id, &cmd, 5000, err, sizeof(err)) == 0)
                snprintf(rt->active_effort, sizeof(rt->active_effort), "%s", s->effort);
        } else snprintf(rt->active_effort, sizeof(rt->active_effort), "%s", s->effort);
    }
    buf_free(&cmd); rt->model_dirty = false;
}
static void pi_build_prompt(AgentSession *s, const char *req_id, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out) {
    buf_puts(out, "{\"id\":"); bs_jstr(out, req_id);
    buf_puts(out, ",\"type\":\"prompt\",\"message\":"); bs_jstr(out, prompt);
    bool fi = true; size_t skipped = 0;
    for (size_t i = 0; imgs && i < n_imgs; i++) {
        if (!imgs[i].b64 || !imgs[i].b64[0] || !imgs[i].mime) continue;
        if (strncmp(imgs[i].mime, "image/", 6) != 0) { skipped++; continue; }
        buf_puts(out, fi ? ",\"images\":[" : ","); fi = false;
        buf_puts(out, "{\"type\":\"image\",\"data\":"); bs_jstr(out, imgs[i].b64);
        buf_puts(out, ",\"mimeType\":"); bs_jstr(out, imgs[i].mime); buf_push_c(out, '}');
    }
    if (skipped) { char sm[128]; snprintf(sm, sizeof(sm), "note: skipped %zu non-image attachment(s) for pi-rpc", skipped); bs_agent_emit_ev(s, "status", sm, NULL, NULL, true); }
    buf_puts(out, fi ? "}" : "]}");
}
static int pi_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs,
                       size_t n_imgs, Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) { if (out_code) *out_code = LLM_PROVIDER_ERROR; return -1; }
    if (bs_agent_is_cancelled(s)) { if (out_code) *out_code = LLM_INTERRUPTED; return -1; }
    bs_harness_cache_ui(s);
    PiRt *rt = (PiRt *)s->harness_rt;
    if (!rt) { rt = (PiRt *)calloc(1, sizeof(*rt)); if (!rt) abort(); s->harness_rt = rt; }
    if (rt->alive && (strcmp(rt->active_provider, s->provider) || strcmp(rt->active_cwd, s->tctx.cwd) ||
                      strcmp(rt->active_harness, s->harness))) pi_close_proc(rt, 200);
    if (rt->alive && (rt->model_dirty || strcmp(rt->active_model, pi_eff_model(s)) || strcmp(rt->active_effort, s->effort)))
        pi_sync_dirty_cfg(s, rt);

    char err_msg[512] = "";
    if (!rt->alive && pi_spawn(s, rt, err_msg, sizeof(err_msg)) != 0) {
        snprintf(s->last_err, sizeof(s->last_err), "%s", err_msg);
        bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false);
        if (out_code) *out_code = LLM_PROVIDER_ERROR;
        return -1;
    }
    size_t turn_num = bs_harness_begin_turn(s, prompt);
    memset(&s->last_stats, 0, sizeof(s->last_stats));
    uint64_t t_start = now_mono_ms(), t_first = 0, last_in = 0, last_out = 0, last_cch = 0, sum_in = 0, sum_out = 0, sum_cch = 0, abort_dl = 0, end_dl = 0;
    char req_id[32]; snprintf(req_id, sizeof(req_id), "bs-%llu", (unsigned long long)(++rt->req_seq));
    Buf pcmd, line, asst_text, asst_think, tmp;
    buf_init(&pcmd); buf_init(&line); buf_init(&asst_text); buf_init(&asst_think); buf_init(&tmp);
    pi_build_prompt(s, req_id, prompt, imgs, n_imgs, &pcmd);

    Arena a; arena_init(&a, 8192);
    int exit_rc = 0; LlmErrorCode code = LLM_OK;
    bool emitted_err = false, saw_text_delta = false, saw_agent_end = false, aborting = false, saw_msg_usage = false;
    if (bs_proc_write_line(&rt->proc, pcmd.data, pcmd.len) != 0) {
        bs_proc_format_err(&rt->proc, "pi process exited unexpectedly", err_msg, sizeof(err_msg)); pi_close_proc(rt, 200);
        exit_rc = -1; code = LLM_PROVIDER_ERROR; emitted_err = true;
        bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false);
    } else for (;;) {
        if (!aborting && bs_agent_is_cancelled(s)) {
            aborting = true; abort_dl = now_mono_ms() + 1500;
            (void)bs_proc_write_line(&rt->proc, "{\"type\":\"abort\"}", 16);
        }
        if (aborting && now_mono_ms() >= abort_dl) {
            pi_close_proc(rt, 200); exit_rc = -1; code = LLM_INTERRUPTED;
            snprintf(err_msg, sizeof(err_msg), "interrupted"); break;
        }
        int wait_ms = 50;
        if (saw_agent_end && !aborting) {
            uint64_t now = now_mono_ms(); if (now >= end_dl) break;
            if (end_dl - now < 50) wait_ms = (int)(end_dl - now);
        }
        int rc = bs_proc_read_line(&rt->proc, wait_ms, aborting ? NULL : s->tctx.cancel_flag, &line);
        if (rc < 0) {
            bs_proc_format_err(&rt->proc, "pi process exited unexpectedly", err_msg, sizeof(err_msg)); pi_close_proc(rt, 200);
            exit_rc = -1; code = LLM_PROVIDER_ERROR; emitted_err = true;
            bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false); break;
        }
        if (rc == 0) { if (saw_agent_end && !aborting && now_mono_ms() >= end_dl) break; continue; }
        arena_reset(&a);
        Json *ev = json_parse(&a, line.data, line.len, NULL, 0);
        if (!ev || ev->kind != J_OBJ) continue;
        const char *tp = json_str(ev, "type", "");

        if (!strcmp(tp, "response")) {
            if (!strcmp(json_str(ev, "id", ""), req_id) && !json_bool(ev, "success", true)) {
                snprintf(err_msg, sizeof(err_msg), "%s", json_str(ev, "error", "pi prompt rejected"));
                exit_rc = -1; code = LLM_PROVIDER_ERROR; emitted_err = true;
                bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false); break;
            }
        } else if (!strcmp(tp, "message_start")) {
            saw_text_delta = false;
        } else if (!strcmp(tp, "message_update")) {
            const Json *ae = json_get(ev, "assistantMessageEvent");
            if (ae && ae->kind == J_OBJ) {
                const char *et = json_str(ae, "type", ""), *d = json_str(ae, "delta", NULL);
                if (!strcmp(et, "text_delta") && d && *d) {
                    if (!t_first) t_first = now_mono_ms();
                    saw_text_delta = true; if (out_final) buf_puts(out_final, d);
                    buf_puts(&asst_text, d); bs_agent_emit_ev(s, "delta", d, NULL, NULL, true);
                } else if (!strcmp(et, "thinking_delta") && d && *d) {
                    if (!t_first) t_first = now_mono_ms();
                    buf_puts(&asst_think, d); bs_agent_emit_ev(s, "thinking", d, NULL, NULL, true);
                }
                uint64_t ui = 0, uo = 0, uc = 0; const Json *part = json_get(ae, "partial");
                if ((pi_extract_usage(ae, &ui, &uo, &uc) || (part && pi_extract_usage(part, &ui, &uo, &uc)) ||
                     pi_extract_usage(json_get(ev, "message"), &ui, &uo, &uc)) && (ui || uo)) {
                    last_in = ui; last_out = uo; if (uc) last_cch = uc;
                    bs_harness_apply_usage(s, ui, uo, uc, t_first > t_start ? (double)(t_first - t_start) : 0.0, (double)(now_mono_ms() - t_start), false);
                }
            }
        } else if (!strcmp(tp, "message_end")) {
            const Json *msg = json_get(ev, "message");
            const char *role = (msg && msg->kind == J_OBJ) ? json_str(msg, "role", "") : "skip";
            if (msg && msg->kind == J_OBJ && (!role[0] || !strcmp(role, "assistant"))) {
                if (!saw_text_delta) {
                    buf_clear(&tmp); bs_sess_text_of_json(json_get(msg, "content"), &tmp);
                    if (tmp.len) {
                        if (!t_first) t_first = now_mono_ms();
                        if (out_final) buf_push(out_final, tmp.data, tmp.len);
                        buf_push(&asst_text, tmp.data, tmp.len); bs_agent_emit_ev(s, "delta", tmp.data, NULL, NULL, true);
                    }
                }
                saw_text_delta = false;
                uint64_t ui = 0, uo = 0, uc = 0;
                if (pi_extract_usage(msg, &ui, &uo, &uc)) { sum_in += ui; sum_out += uo; sum_cch += uc; if (ui) last_in = ui; if (uo) last_out = uo; if (uc) last_cch = uc; saw_msg_usage = true; }
                const char *sr = json_str(msg, "stopReason", "");
                if (!strcmp(sr, "error") || !strcmp(sr, "aborted")) {
                    const char *em = json_str(msg, "errorMessage", NULL);
                    snprintf(err_msg, sizeof(err_msg), "%s", (em && *em) ? em : (!strcmp(sr, "aborted") ? "aborted" : "assistant error"));
                    exit_rc = -1; code = !strcmp(sr, "aborted") ? LLM_INTERRUPTED : LLM_PROVIDER_ERROR;
                } else if (!aborting && exit_rc != 0 && !emitted_err) { exit_rc = 0; code = LLM_OK; err_msg[0] = '\0'; }
            }
        } else if (!strcmp(tp, "tool_execution_start")) {
            const Json *args = json_get(ev, "args"); buf_clear(&tmp);
            if (args && args->kind == J_STR) buf_push(&tmp, args->u.str.s, args->u.str.len);
            else if (args) json_write(&tmp, args);
            bs_agent_emit_ev(s, "tool_start", tmp.data ? tmp.data : "", json_str(ev, "toolName", "tool"), NULL, true);
        } else if (!strcmp(tp, "tool_execution_end")) {
            const Json *res = json_get(ev, "result"); buf_clear(&tmp);
            if (res && res->kind == J_OBJ && json_get(res, "content")) bs_sess_text_of_json(json_get(res, "content"), &tmp);
            if (!tmp.len && res) { if (res->kind == J_STR) buf_push(&tmp, res->u.str.s, res->u.str.len); else json_write(&tmp, res); }
            bs_agent_emit_ev(s, "tool_end", tmp.data ? tmp.data : "", json_str(ev, "toolName", "tool"), NULL, !json_bool(ev, "isError", false));
        } else if (!strcmp(tp, "agent_settled")) { break; }
        else if (!strcmp(tp, "agent_end")) {
            if (!json_bool(ev, "willRetry", false)) { if (aborting) break; saw_agent_end = true; end_dl = now_mono_ms() + 100; }
        } else (void)pi_handle_status_event(s, rt, tp, ev);
    }

    if (aborting && exit_rc == 0) { exit_rc = -1; code = LLM_INTERRUPTED; snprintf(err_msg, sizeof(err_msg), "interrupted"); }
    if (exit_rc != 0 && !emitted_err && !aborting) bs_agent_emit_ev(s, "error", err_msg[0] ? err_msg : llm_error_code_str(code), NULL, NULL, false);
    uint64_t ci = saw_msg_usage ? sum_in : last_in, co = saw_msg_usage ? sum_out : last_out, cc = saw_msg_usage ? sum_cch : last_cch;
    if (ci || co || t_first)
        bs_harness_apply_usage(s, ci, co, cc, t_first > t_start ? (double)(t_first - t_start) : 0.0, (double)(now_mono_ms() - t_start), true);
    bs_harness_end_turn(s, turn_num, rt->active_model[0] ? rt->active_model : s->harness, asst_text.data, asst_think.data, exit_rc, code, err_msg);
    arena_free(&a); buf_free(&tmp); buf_free(&asst_think); buf_free(&asst_text); buf_free(&line); buf_free(&pcmd);
    if (out_code) *out_code = code;
    return exit_rc;
}
static int pi_compact(AgentSession *s) {
    PiRt *rt = s ? (PiRt *)s->harness_rt : NULL; if (!rt || !rt->alive) return 0;
    char req_id[32], err[256]; snprintf(req_id, sizeof(req_id), "bs-%llu", (unsigned long long)(++rt->req_seq));
    Buf cmd; buf_init(&cmd); buf_puts(&cmd, "{\"id\":"); bs_jstr(&cmd, req_id); buf_puts(&cmd, ",\"type\":\"compact\"}");
    int rc = pi_send_rpc(s, rt, req_id, &cmd, 30000, err, sizeof(err)); buf_free(&cmd); return rc;
}
const BsHarnessOps bs_harness_pi_ops = { "pi-rpc", HARNESS_PROTO_PI_RPC, pi_run_turn, pi_compact, pi_on_config_change, pi_shutdown };