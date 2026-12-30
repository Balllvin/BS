#include "bs_agent.h"

const char *bs_agent_resolve_key(AgentSession *s, const char *prov) {
    if (!s || !prov) return NULL;
    if (!s->cached_key_prov || strcmp(s->cached_key_prov, prov) != 0) { free(s->cached_key_prov); free(s->cached_key_val); s->cached_key_prov = bs_strdup(prov); s->cached_key_val = get_api_key(&s->cfg, prov); }
    return s->cached_key_val;
}
void bs_agent_emit_ev(const AgentSession *s, const char *kind, const char *text, const char *tool, const LiveStats *st, bool ok) {
    if (!s || !s->ev_cb) return;
    AgentUiEvent ev = { kind, text, tool, st, ok }; s->ev_cb(&ev, s->ev_ctx);
}
static char **copy_str_arr(char *const *src, size_t n) {
    if (!src || !n) return NULL;
    char **dst = (char **)calloc(n, sizeof(char *));
    for (size_t i = 0; i < n; i++) dst[i] = bs_strdup(src[i]);
    return dst;
}
static void copy_missing_providers(BsConfig *dst, const BsConfig *src) {
    for (size_t i = 0; i < src->n_providers; i++) {
        const ProviderConfig *sp = &src->providers[i]; if (!sp->name || config_find_provider(dst, sp->name)) continue;
        ProviderConfig *np = (ProviderConfig *)realloc(dst->providers, (dst->n_providers + 1) * sizeof(ProviderConfig)); if (!np) abort();
        dst->providers = np; ProviderConfig *dp = &dst->providers[dst->n_providers++]; memset(dp, 0, sizeof(*dp));
        dp->name = bs_strdup(sp->name);
        if (sp->base_url) dp->base_url = bs_strdup(sp->base_url);
        if (sp->preset) dp->preset = bs_strdup(sp->preset);
        if (sp->key_env) dp->key_env = bs_strdup(sp->key_env);
        if (sp->api) dp->api = bs_strdup(sp->api);
        if (sp->tunnel_host) dp->tunnel_host = bs_strdup(sp->tunnel_host);
        if (sp->tunnel_remote_host) dp->tunnel_remote_host = bs_strdup(sp->tunnel_remote_host);
        if (sp->raw_json) dp->raw_json = bs_strdup(sp->raw_json);
        dp->models = copy_str_arr(sp->models, sp->n_models); dp->n_models = sp->n_models;
        dp->no_key = sp->no_key; dp->has_tunnel = sp->has_tunnel; dp->tunnel_remote_port = sp->tunnel_remote_port; dp->tunnel_local_port = sp->tunnel_local_port;
        if (sp->headers && sp->n_headers) { dp->headers = (HttpHeader *)calloc(sp->n_headers, sizeof(HttpHeader)); if (!dp->headers) abort(); for (size_t k = 0; k < sp->n_headers; k++) { dp->headers[k].name = sp->headers[k].name ? bs_strdup(sp->headers[k].name) : NULL; dp->headers[k].value = sp->headers[k].value ? bs_strdup(sp->headers[k].value) : NULL; } dp->n_headers = sp->n_headers; }
    }
}
static void copy_cfg_overrides(BsConfig *dst, const BsConfig *src, const char *cwd) {
    config_load(dst, cwd, true); if (!src) return;
    copy_missing_providers(dst, src);
    struct { char **d; const char *s; } strs[] = {
        { &dst->provider, src->provider }, { &dst->model, src->model }, { &dst->mode, src->mode },
        { &dst->effort, src->effort }, { &dst->vision_model, src->vision_model }, { &dst->model_variant, src->model_variant },
        { &dst->harness, src->harness }, { &dst->harness_mode, src->harness_mode }, { &dst->reasoning_display, src->reasoning_display }, { &dst->sandbox, src->sandbox }, { &dst->rules, src->rules }, { &dst->web_model, src->web_model }, { &dst->lora_override, src->lora_override },
    };
    for (size_t i = 0; i < sizeof(strs) / sizeof(strs[0]); i++) if (strs[i].s) { free(*strs[i].d); *strs[i].d = bs_strdup(strs[i].s); }
    dst->harness_explicit = src->harness_explicit;
    if (src->n_harnesses) { harness_cfg_free(dst->harnesses, dst->n_harnesses); dst->harnesses = harness_cfg_clone(src->harnesses, src->n_harnesses); dst->n_harnesses = src->n_harnesses; }
    for (size_t i = 0; i < src->n_harness_loras; i++) (void)bs_harness_set_lora_map(dst, src->harness_loras[i].name, src->harness_loras[i].value);
    dst->agents_skills = src->agents_skills; dst->tool_network = src->tool_network; dst->team = src->team;
    dst->plan_mode = src->plan_mode; dst->show_thinking = src->show_thinking;
    dst->remember_tool_approvals = src->remember_tool_approvals; dst->update_check = src->update_check; dst->no_mcp = src->no_mcp;
    if (src->web_tools >= 0) dst->web_tools = src->web_tools;
    dst->max_agents = src->max_agents; dst->max_total_agents = src->max_total_agents;
    if (src->max_subagents) dst->max_subagents = src->max_subagents;
    if (src->max_steps) dst->max_steps = src->max_steps;
    if (src->max_repeat_tool_calls) dst->max_repeat_tool_calls = src->max_repeat_tool_calls;
    if (src->compact_threshold) dst->compact_threshold = src->compact_threshold;
    if (src->kv_cache_ttl) dst->kv_cache_ttl = src->kv_cache_ttl;
    if (src->n_allow_rules) { str_list_free(dst->allow_rules, dst->n_allow_rules); dst->allow_rules = copy_str_arr(src->allow_rules, src->n_allow_rules); dst->n_allow_rules = src->n_allow_rules; }
    if (src->n_deny_rules) { str_list_free(dst->deny_rules, dst->n_deny_rules); dst->deny_rules = copy_str_arr(src->deny_rules, src->n_deny_rules); dst->n_deny_rules = src->n_deny_rules; }
}

typedef struct ParentSidNode { char sid[80], psid[80]; struct ParentSidNode *next; } ParentSidNode;
static pthread_mutex_t g_psid_mu = PTHREAD_MUTEX_INITIALIZER;
static ParentSidNode *g_psid_head = NULL;

static void save_parent_sid(const char *sid, const char *psid) {
    ParentSidNode *nd = (ParentSidNode *)calloc(1, sizeof(*nd));
    if (!nd) return;
    snprintf(nd->sid, sizeof(nd->sid), "%s", sid); snprintf(nd->psid, sizeof(nd->psid), "%s", psid);
    pthread_mutex_lock(&g_psid_mu); nd->next = g_psid_head; g_psid_head = nd; pthread_mutex_unlock(&g_psid_mu);
}
static void take_parent_sid(const char *sid, char *out, size_t cap) {
    if (out && cap) out[0] = '\0';
    if (!sid || !*sid) return;
    pthread_mutex_lock(&g_psid_mu);
    for (ParentSidNode **pp = &g_psid_head; *pp; pp = &(*pp)->next) {
        if (!strcmp((*pp)->sid, sid)) {
            ParentSidNode *hit = *pp; *pp = hit->next;
            if (out && cap) snprintf(out, cap, "%s", hit->psid);
            free(hit); break;
        }
    }
    pthread_mutex_unlock(&g_psid_mu);
}

static char g_sess_warned[32][80];
static size_t g_sess_warned_pos = 0;

static void warn_session_io_once(const AgentSession *s, const char *msg) {
    if (!s || !s->session_id[0]) return;
    bool seen = false;
    pthread_mutex_lock(&g_psid_mu);
    for (size_t i = 0; i < 32; i++) if (!strcmp(g_sess_warned[i], s->session_id)) { seen = true; break; }
    if (!seen) { snprintf(g_sess_warned[g_sess_warned_pos], sizeof(g_sess_warned[0]), "%s", s->session_id); g_sess_warned_pos = (g_sess_warned_pos + 1) % 32; }
    pthread_mutex_unlock(&g_psid_mu);
    if (!seen) bs_agent_emit_ev(s, "status", msg, NULL, NULL, false);
}
void bs_agent_append_session_str(AgentSession *s, const char *type, const char *data_json) {
    if (s->no_session) return;
    if (!s->session_file[0] && s->session_id[0]) {
        char psid[80] = "";
        if (s->tctx.subagent_depth > 0) take_parent_sid(s->session_id, psid, sizeof(psid));
        if (session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model, mode_id_name(s->tctx.mode),
                                s->tctx.subagent_depth > 0 ? "subagent" : NULL, psid[0] ? psid : NULL,
                                (size_t)s->tctx.subagent_depth, s->session_file, sizeof(s->session_file)) != 0 || !s->session_file[0]) {
            warn_session_io_once(s, "warning: failed to create session file; transcript will not be saved");
            return;
        }
    }
    if (!s->session_file[0]) return;
    if (session_append_event(s->session_file, s->seq++, type, data_json) != 0)
        warn_session_io_once(s, "warning: failed to append to session file; transcript may be incomplete");
}

static bool csv_contains(const char *csv, const char *name) {
    if (!csv || !*csv || !name) return false;
    size_t nl = strlen(name);
    for (const char *p = csv; *p; ) {
        const char *c = strchr(p, ',');
        size_t len = c ? (size_t)(c - p) : strlen(p);
        while (len && isspace((unsigned char)*p)) { p++; len--; }
        while (len && isspace((unsigned char)p[len - 1])) len--;
        if (len == nl && !memcmp(p, name, nl)) return true;
        if (!c) break;
        p = c + 1;
    }
    return false;
}
bool bs_agent_tool_allowed(const AgentSession *s, const char *name) {
    if (csv_contains(s->disallowed_tools_csv, name)) return false;
    if (s->allowed_tools_csv && *s->allowed_tools_csv) return csv_contains(s->allowed_tools_csv, name);
    return true;
}
void bs_agent_append_agents_md(const char *cwd, Buf *out) {
    if (!out) return;
    BsPaths bp; bs_paths_get(&bp);
    char gpath[PATH_MAX] = "", ppath[PATH_MAX] = "", greal[PATH_MAX] = "", preal[PATH_MAX] = "";
    if (bp.home[0]) bs_path_join2(gpath, sizeof(gpath), bp.home, ".agents/AGENTS.md");
    if (cwd && cwd[0]) bs_path_join2(ppath, sizeof(ppath), cwd, "AGENTS.md");
    const char *paths[2] = { gpath, ppath };
    const char *hdrs[2] = { "\nGlobal instructions (~/.agents/AGENTS.md):\n", "\nProject instructions (AGENTS.md):\n" };
    Buf b; buf_init(&b);
    for (int i = 0; i < 2; i++) {
        if (!paths[i][0]) continue;
        struct stat st;
        if (stat(paths[i], &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (i == 0) {
            if (!realpath(paths[0], greal)) snprintf(greal, sizeof(greal), "%s", paths[0]);
        } else {
            if (!realpath(paths[1], preal)) snprintf(preal, sizeof(preal), "%s", paths[1]);
            if (greal[0] && !strcmp(greal, preal)) continue;
        }
        buf_clear(&b);
        if (read_file_buf(paths[i], 65536, &b) != 0 || bs_str_is_blank(b.data, b.len)) continue;
        buf_puts(out, hdrs[i]); buf_push(out, b.data, b.len);
        if (b.len == 0 || b.data[b.len - 1] != '\n') buf_push_c(out, '\n');
    }
    buf_free(&b);
}
void bs_agent_build_tools_array(const AgentSession *s, bool inc_ptc, bool inc_sub, Buf *out) {
    Buf base; buf_init(&base);
    builtin_tool_schemas(&s->tctx, inc_ptc, inc_sub, &base);
    Arena a; arena_init(&a, 8192);
    Json *arr = json_parse(&a, base.data, base.len, NULL, 0);
    buf_free(&base);
    Json *final = json_new_arr(&a);
    if (arr && arr->kind == J_ARR) {
        for (size_t i = 0; i < arr->u.arr.len; i++) {
            const char *nm = json_str(json_get(arr->u.arr.items[i], "function"), "name", "");
            if (*nm && bs_agent_tool_allowed(s, nm)) json_arr_push(&a, final, arr->u.arr.items[i]);
        }
    }
    for (size_t i = 0; i < s->tctx.n_mcp_tools; i++) {
        const McpTool *mt = &s->tctx.mcp_tools[i];
        if (!bs_agent_tool_allowed(s, mt->name)) continue;
        Json *wrap = json_new_obj(&a), *fn = json_new_obj(&a);
        json_obj_set(&a, wrap, "type", json_new_str(&a, "function"));
        json_obj_set(&a, fn, "name", json_new_str(&a, mt->name));
        json_obj_set(&a, fn, "description", json_new_str(&a, mt->description ? mt->description : "MCP tool"));
        Json *p = mt->schema_json ? json_parse(&a, mt->schema_json, strlen(mt->schema_json), NULL, 0) : NULL;
        if (!p) { p = json_new_obj(&a); json_obj_set(&a, p, "type", json_new_str(&a, "object")); }
        json_obj_set(&a, fn, "parameters", p);
        json_obj_set(&a, wrap, "function", fn);
        json_arr_push(&a, final, wrap);
    }
    json_write(out, final);
    arena_free(&a);
}
static void parse_assistant_content(Arena *a, const Json *msg, Buf *txt, Buf *think, Buf *tcb) {
    const char *rc_str = json_str(msg, "reasoning_content", NULL);
    if (rc_str && *rc_str) buf_puts(think, rc_str);
    const Json *content = json_get(msg, "content"), *tcs = json_get(msg, "tool_calls");
    if (tcs && tcs->kind == J_ARR && tcs->u.arr.len) json_write(tcb, tcs);
    if (!content) return;
    if (content->kind == J_STR) { buf_push(txt, content->u.str.s, content->u.str.len); return; }
    if (content->kind != J_ARR) return;

    Json *arr = (tcb->len == 0) ? json_new_arr(a) : NULL;
    for (size_t i = 0; i < content->u.arr.len; i++) {
        const Json *it = content->u.arr.items[i];
        if (!it || it->kind != J_OBJ) continue;
        const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "text") || !strcmp(ct, "input_text") || !strcmp(ct, "output_text")) {
            const char *t = json_str(it, "text", NULL);
            if (t) { if (txt->len) buf_push_c(txt, '\n'); buf_puts(txt, t); }
        } else if (!strcmp(ct, "thinking") && !(rc_str && *rc_str)) {
            const char *th = json_str(it, "thinking", NULL);
            if (!th || !*th) th = json_str(it, "text", NULL);
            if (th && *th) { if (think->len) buf_push_c(think, '\n'); buf_puts(think, th); }
        } else if (arr && (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call"))) {
            const char *id = json_str(it, "id", json_str(it, "callId", "call_0"));
            const char *nm = json_str(it, "name", json_str(it, "toolName", ""));
            Json *av = json_get(it, "arguments");
            if (!av) av = json_get(it, "input");
            Buf ab; buf_init(&ab);
            if (av && av->kind == J_STR) buf_puts(&ab, av->u.str.s);
            else if (av) json_write(&ab, av);
            else buf_puts(&ab, "{}");
            if (*nm) { Json *tc = json_new_obj(a), *fn = json_new_obj(a); json_obj_set(a, fn, "name", json_new_str(a, nm)); json_obj_set(a, fn, "arguments", json_new_str(a, ab.data)); json_obj_set(a, tc, "id", json_new_str(a, id)); json_obj_set(a, tc, "type", json_new_str(a, "function")); json_obj_set(a, tc, "function", fn); json_arr_push(a, arr, tc); }
            buf_free(&ab);
        }
    }
    if (arr && arr->u.arr.len) json_write(tcb, arr);
}

typedef struct { AgentSession *s; Arena a; Buf txt, think, tcb; bool turn_open; char resumed_harness[64]; } ResumeCtx;

static int resume_line_cb(const char *line, size_t len, void *vctx) {
    ResumeCtx *rc = (ResumeCtx *)vctx; AgentSession *s = rc->s;
    arena_reset(&rc->a);
    Json *ev = json_parse(&rc->a, line, len, NULL, 0);
    if (!ev || ev->kind != J_OBJ) return 0;
    int64_t seq = json_i64(ev, "seq", -1);
    if (seq >= 0 && (uint64_t)seq >= s->seq) s->seq = (uint64_t)seq + 1;
    const char *tp = json_str(ev, "type", "");
    const Json *data = json_get(ev, "data");

    if (!strcmp(tp, "session/compact")) { bs_agent_history_clear(s); const char *sum = json_str(data, "summary", ""); if (*sum) { buf_clear(&rc->txt); buf_printf(&rc->txt, "[Previous conversation summary]\n%s", sum); bs_agent_push_user_msg(s, rc->txt.data, rc->txt.len); } }
    else if (!strcmp(tp, "turn/start") || !strcmp(tp, "harness/switch")) { const char *hn = json_str(data, "harness", NULL); if (hn && *hn) snprintf(rc->resumed_harness, sizeof(rc->resumed_harness), "%s", hn); if (tp[0] == 't') rc->turn_open = true; }
    else if (!strcmp(tp, "turn/end")) { rc->turn_open = false; s->turns++; } else if (!strcmp(tp, "user/message")) {
        const Json *msg = json_get(data, "message"), *uc = json_get(data, "content");
        if (!uc && msg) uc = json_get(msg, "content");
        buf_clear(&rc->txt); bs_sess_text_of_json(uc, &rc->txt);
        if (rc->txt.len) bs_agent_push_user_msg(s, rc->txt.data, rc->txt.len);
    } else if (!strcmp(tp, "assistant/message")) {
        const Json *usage = json_get(data, "usage"), *perf = json_get(data, "perf");
        int64_t ji = usage ? json_i64(usage, "inputTokens", 0) : 0, jo = usage ? json_i64(usage, "outputTokens", 0) : 0, jc = usage ? json_i64(usage, "cachedTokens", 0) : 0;
        uint64_t u_in = ji > 0 ? (uint64_t)ji : 0, u_out = jo > 0 ? (uint64_t)jo : 0, u_cch = jc > 0 ? (uint64_t)jc : 0;
        if (usage) { s->total_in += u_in; s->total_out += u_out; s->total_cached += u_cch; if (u_in > 0) { s->last_stats.prompt_tokens = u_in; s->last_stats.completion_tokens = u_out; s->last_stats.cached_tokens = u_cch; } }
        if (perf && perf->kind == J_OBJ) {
            double tm = json_num(perf, "totalMs", 0.0), tt = json_num(perf, "ttftMs", -1.0);
            if (tm > 0.0) { s->total_decode_tok += (double)u_out; s->total_decode_s += tm / 1000.0; }
            if (tt > 0.0) { s->total_ttft_ms += tt; s->n_ttft++; }
        }
        buf_clear(&rc->txt); buf_clear(&rc->think); buf_clear(&rc->tcb);
        parse_assistant_content(&rc->a, json_get(data, "message"), &rc->txt, &rc->think, &rc->tcb);
        if (rc->txt.len || rc->tcb.len || rc->think.len) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"assistant\",\"content\":");
            bs_jstr_n(&b, rc->txt.data ? rc->txt.data : "", rc->txt.len);
            if (rc->think.len) { buf_puts(&b, ",\"reasoning_content\":"); bs_jstr_n(&b, rc->think.data, rc->think.len); }
            if (rc->tcb.len) { buf_puts(&b, ",\"tool_calls\":"); buf_push(&b, rc->tcb.data, rc->tcb.len); }
            buf_push_c(&b, '}');
            bs_agent_history_push_take(s, &b);
        }
    } else if (!strcmp(tp, "tool/result")) {
        const Json *msg = json_get(data, "message");
        const char *tid = json_str(msg, "toolCallId", json_str(msg, "tool_call_id", "call_0"));
        buf_clear(&rc->txt); bs_sess_text_of_json(json_get(msg, "content"), &rc->txt);
        Buf b; buf_init(&b);
        buf_puts(&b, "{\"role\":\"tool\",\"tool_call_id\":"); bs_jstr(&b, tid);
        buf_puts(&b, ",\"content\":"); bs_jstr_n(&b, rc->txt.data ? rc->txt.data : "", rc->txt.len);
        buf_push_c(&b, '}');
        bs_agent_history_push_take(s, &b);
    }
    return 0;
}
int load_image_attachment(const char *path, ImageAttachment *out, char *err, size_t err_cap) {
    if (!path || !out) return -1;
    memset(out, 0, sizeof(*out));
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) { if (err) snprintf(err, err_cap, "attachment not found: %s", path); return -1; }
    if (st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) { if (err) snprintf(err, err_cap, "attachment size invalid (max 64 MB): %s", path); return -1; }
    Buf raw; buf_init(&raw);
    if (read_file_buf(path, 64 * 1024 * 1024 + 1, &raw) != 0) {
        buf_free(&raw); if (err) snprintf(err, err_cap, "failed to read attachment: %s", path); return -1;
    }
    const uint8_t *u = (const uint8_t *)raw.data;
    const char *mime = bs_sniff_media_mime(u, raw.len);
    if (!mime) { buf_free(&raw); if (err) snprintf(err, err_cap, "unsupported attachment format (PNG/JPEG/GIF/WebP/PDF only): %s", path); return -1; }
    if (strcmp(mime, "application/pdf") != 0 && raw.len > 32 * 1024 * 1024) {
        buf_free(&raw); if (err) snprintf(err, err_cap, "image size invalid (max 32 MB): %s", path); return -1;
    }
    Buf b64; buf_init(&b64); b64_encode(u, raw.len, &b64); buf_free(&raw);
    out->path = bs_strdup(path); out->mime = bs_strdup(mime); out->b64 = buf_take(&b64, NULL);
    return 0;
}
void image_attachment_free(ImageAttachment *img) {
    if (!img) return;
    free(img->path); free(img->mime); free(img->b64); memset(img, 0, sizeof(*img));
}
void agent_refresh_route(AgentSession *s) {
    tunnel_mgr_close(s->tunnel_mgr); s->tunnel_mgr = NULL;
    s->active_base_url[0] = s->active_pin[0] = s->active_token[0] = '\0';
    snprintf(s->transport, sizeof(s->transport), "direct");
    s->tunnel_mgr = tunnel_mgr_open(&s->cfg, s->provider, s->active_base_url, sizeof(s->active_base_url),
                                    s->active_pin, sizeof(s->active_pin), s->active_token, sizeof(s->active_token),
                                    s->transport, sizeof(s->transport));
    if (!s->transport[0]) snprintf(s->transport, sizeof(s->transport), "direct");
    if (!s->active_base_url[0]) base_url_for_provider(&s->cfg, s->provider, s->active_base_url, sizeof(s->active_base_url));
}
int bs_agent_start_inner(AgentSession *s, const BsConfig *cfg, const char *cwd,
                         const char *resume_query, bool continue_latest, bool no_session,
                         int depth, const char *parent_sid, const HiddenPaths *shared_hp,
                         McpClient **shared_mcp_c, size_t n_mcp_c, McpTool *shared_mcp_t, size_t n_mcp_t) {
    memset(s, 0, sizeof(*s));
    char cbuf[PATH_MAX];
    if (!cwd || !*cwd) { if (!getcwd(cbuf, sizeof(cbuf))) snprintf(cbuf, sizeof(cbuf), "."); cwd = cbuf; }
    normalize_lexical_path(cwd, s->tctx.cwd, sizeof(s->tctx.cwd));
    copy_cfg_overrides(&s->cfg, cfg, s->tctx.cwd);
    s->tctx.cfg = &s->cfg; s->tctx.subagent_depth = depth; s->tctx.sub_wake_cb = bs_agent_sub_wake_check; s->tctx.sub_wake_ctx = s;
    split_model_target(s->cfg.model, s->cfg.provider, s->provider, sizeof(s->provider), s->model, sizeof(s->model));
    if (s->cfg.effort && s->cfg.effort[0]) snprintf(s->effort, sizeof(s->effort), "%s", s->cfg.effort);
    if (s->cfg.model_variant && s->cfg.model_variant[0]) snprintf(s->variant, sizeof(s->variant), "%s", s->cfg.model_variant);
    if (s->cfg.lora_override && s->cfg.lora_override[0] && strcasecmp(s->cfg.lora_override, "inherit")) snprintf(s->lora_override, sizeof(s->lora_override), "%s", s->cfg.lora_override);
    const char *hc = harness_canonical_name(&s->cfg, s->cfg.harness); snprintf(s->harness, sizeof(s->harness), "%s", hc ? hc : "native");
    bs_harness_cache_ui(s);

    bool strict = false;
    s->tctx.mode = parse_mode_id(s->cfg.mode, NULL);
    if (!s->cfg.plan_mode && s->tctx.mode == MODE_PLAN) s->tctx.mode = MODE_ASK;
    s->tctx.sandbox = resolve_sandbox_preset(s->cfg.sandbox, s->tctx.mode, &strict);
    s->tctx.allow_net = s->cfg.tool_network && !strict;
    s->tctx.web_enabled = (s->cfg.web_tools < 0) ? (!strcmp(s->provider, "openrouter")) : (s->cfg.web_tools > 0);
    s->no_session = no_session;
    if (shared_hp) s->tctx.hidden = *shared_hp;
    else hidden_paths_build(s->tctx.cwd, &s->tctx.hidden);

    if (depth == 0) {
        sweep_kv_cache(s->cfg.kv_cache_ttl);
        if (!s->cfg.no_mcp && s->cfg.n_mcp_servers > 0) {
            s->tctx.mcp_clients = (McpClient **)calloc(s->cfg.n_mcp_servers, sizeof(McpClient *));
            for (size_t i = 0; i < s->cfg.n_mcp_servers; i++) {
                if (!s->cfg.mcp_servers[i].enabled) continue;
                McpClient *mc = mcp_connect(&s->cfg.mcp_servers[i], 5000);
                s->tctx.mcp_clients[s->tctx.n_mcp_clients++] = mc;
                if (!mc) { char msg[192]; snprintf(msg, sizeof(msg), "MCP server '%s' failed to connect (skipped)", s->cfg.mcp_servers[i].name ? s->cfg.mcp_servers[i].name : "?"); bs_agent_emit_ev(s, "status", msg, NULL, NULL, false); continue; }
                McpTool *mt = NULL; size_t n_mt = 0;
                if (mcp_list_tools(mc, s->cfg.mcp_servers[i].name, &mt, &n_mt) == 0 && n_mt > 0) {
                    McpTool *nm = (McpTool *)realloc(s->tctx.mcp_tools, (s->tctx.n_mcp_tools + n_mt) * sizeof(McpTool));
                    if (nm) { s->tctx.mcp_tools = nm; memcpy(nm + s->tctx.n_mcp_tools, mt, n_mt * sizeof(McpTool)); s->tctx.n_mcp_tools += n_mt; free(mt); }
                    else mcp_tools_free(mt, n_mt);
                }
            }
            s->tctx.owns_mcp = true;
        }
    } else {
        s->tctx.mcp_clients = shared_mcp_c; s->tctx.n_mcp_clients = n_mcp_c;
        s->tctx.mcp_tools = shared_mcp_t; s->tctx.n_mcp_tools = n_mcp_t; s->tctx.owns_mcp = false;
    }

    agent_refresh_route(s);

    if (!no_session && depth == 0 && (continue_latest || (resume_query && *resume_query))) {
        SessionMeta meta;
        if (session_find(continue_latest ? "last" : resume_query, s->tctx.cwd, &meta) == 0) {
            snprintf(s->session_id, sizeof(s->session_id), "%s", meta.id);
            snprintf(s->session_file, sizeof(s->session_file), "%s", meta.file);
            struct stat cwd_st;
            if (meta.cwd[0] && stat(meta.cwd, &cwd_st) != 0 && session_reanchor_cwd(meta.file, s->tctx.cwd, NULL) == 0) {
                SessionMeta moved;
                if (session_find(meta.id, s->tctx.cwd, &moved) == 0) snprintf(s->session_file, sizeof(s->session_file), "%s", moved.file);
            }
            s->seq = 4;
            ResumeCtx rctx = { .s = s }; arena_init(&rctx.a, 4096);
            buf_init(&rctx.txt); buf_init(&rctx.think); buf_init(&rctx.tcb);
            session_stream_events(s->session_file, resume_line_cb, &rctx);
            s->resumed_interrupted = rctx.turn_open;
            if (!s->cfg.harness_explicit && rctx.resumed_harness[0]) { const char *rh = harness_canonical_name(&s->cfg, rctx.resumed_harness); if (rh) { snprintf(s->harness, sizeof(s->harness), "%s", rh); bs_harness_cache_ui(s); } }
            if (s->total_decode_s > 0.0) s->avg_tok_s = round((s->total_decode_tok / s->total_decode_s) * 10.0) / 10.0;
            if (s->n_ttft > 0) s->avg_ttft_ms = round((s->total_ttft_ms / (double)s->n_ttft) * 10.0) / 10.0;
            if (s->avg_tok_s > 0.0 || s->n_ttft > 0 || s->total_in > 0) { s->last_stats.has_stats = true; s->last_stats.decode_tok_s = s->avg_tok_s; s->last_stats.ttft_ms = s->avg_ttft_ms; if (s->total_in > 0) { double p = round(((double)s->total_cached / (double)s->total_in) * 1000.0) / 10.0; s->last_stats.cache_hit_pct = p > 100.0 ? 100.0 : p; } }
            arena_free(&rctx.a); buf_free(&rctx.txt); buf_free(&rctx.think); buf_free(&rctx.tcb);
        } else if (resume_query && *resume_query) {
            agent_shutdown(s); return -1;
        }
    }

    if (!s->session_id[0]) { gen_uuid_v4(s->session_id); s->seq = 4; }
    if (depth > 0 && parent_sid && *parent_sid) save_parent_sid(s->session_id, parent_sid);
    s->tctx.session_id = bs_strdup(s->session_id); s->tctx.session_file = s->session_file;
    s->tctx.history = s->history; s->tctx.n_history = s->n_history;
    return 0;
}
int agent_start(AgentSession *s, const BsConfig *cfg, const char *cwd,
                const char *resume_query, bool continue_latest, bool no_session) {
    return bs_agent_start_inner(s, cfg, cwd, resume_query, continue_latest, no_session, 0, NULL, NULL, NULL, 0, NULL, 0);
}
void agent_shutdown(AgentSession *s) {
    if (!s) return;
    harness_shutdown(s); bs_agent_subpool_free(s);
    if (s->session_id[0]) take_parent_sid(s->session_id, NULL, 0);
    if (s->tctx.ptc_runner) { ptc_stop(s->tctx.ptc_runner); s->tctx.ptc_runner = NULL; }
    if (s->tctx.bg_jobs) { bg_jobs_free(s->tctx.bg_jobs); s->tctx.bg_jobs = NULL; }
    if (s->tctx.screen_mgr) { screen_mgr_free(s->tctx.screen_mgr); s->tctx.screen_mgr = NULL; }
    if (s->tctx.owns_mcp) {
        for (size_t i = 0; i < s->tctx.n_mcp_clients; i++) if (s->tctx.mcp_clients[i]) mcp_disconnect(s->tctx.mcp_clients[i]);
        free(s->tctx.mcp_clients); mcp_tools_free(s->tctx.mcp_tools, s->tctx.n_mcp_tools);
    }
    if (s->tctx.subagent_depth == 0) hidden_paths_free(&s->tctx.hidden);
    str_list_free(s->tctx.session_allows, s->tctx.n_session_allows);
    free(s->tctx.todos_json); free(s->tctx.session_id);
    tunnel_mgr_close(s->tunnel_mgr); bs_agent_history_clear(s); bs_agent_liveness_free(s);
    free(s->cached_key_prov); free(s->cached_key_val);
    free(s->extra_rules); free(s->allowed_tools_csv); free(s->disallowed_tools_csv);
    config_free(&s->cfg); memset(s, 0, sizeof(*s));
}
static uint64_t lv_fnv1a(const char *p, size_t n) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)p[i]; h *= 1099511628211ULL; }
    return h ? h : 1ULL;
}
static bool lv_hset_insert(BsHashSet64 *hs, uint64_t key, size_t max_cap) {
    if (!key) key = 1ULL;
    if (!hs->cap || ((hs->len + 1) * 10 >= hs->cap * 7 && hs->cap < max_cap)) {
        size_t ncap = hs->cap ? hs->cap * 2 : 64;
        uint64_t *ns = (uint64_t *)calloc(ncap, sizeof(uint64_t)); if (!ns) abort();
        for (size_t i = 0; i < hs->cap; i++) if (hs->slots[i]) {
            size_t p = (size_t)(hs->slots[i] & (ncap - 1));
            while (ns[p]) p = (p + 1) & (ncap - 1);
            ns[p] = hs->slots[i];
        }
        free(hs->slots); hs->slots = ns; hs->cap = ncap;
    }
    size_t mask = hs->cap - 1, idx = (size_t)(key & mask), lim = (hs->len * 10 >= hs->cap * 7) ? 32 : hs->cap;
    for (size_t k = 0; k < lim; k++, idx = (idx + 1) & mask) {
        if (hs->slots[idx] == key) return false;
        if (!hs->slots[idx]) { hs->slots[idx] = key; hs->len++; return true; }
    }
    hs->slots[(size_t)(key & mask)] = key; return true;
}
static bool lv_is_mutating_tool(const char *name, const char *args) {
    if (!name || !*name) return false;
    if (!strcmp(name, "write") || !strcmp(name, "edit") || !strcmp(name, "apply_patch") || !strcmp(name, "bash") || !strcmp(name, "run_code") || !strcmp(name, "user_tiles") || !strcmp(name, "subagent") || !strncmp(name, "subagent_", 9) || !strncmp(name, "mcp__", 5)) return true;
    if ((strcmp(name, "bg_job") && strcmp(name, "screen")) || !args || !*args) return false;
    Arena a; arena_init(&a, 1024); Json *v = json_parse(&a, args, strlen(args), NULL, 0);
    const char *act = (v && v->kind == J_OBJ) ? json_str(v, "action", "") : "";
    bool mut = !strcmp(name, "bg_job") ? !strcmp(act, "kill") : (*act && strcmp(act, "list") && strcmp(act, "screenshot") && strcmp(act, "windows"));
    arena_free(&a); return mut;
}
void bs_agent_liveness_free(AgentSession *s) {
    if (!s) return;
    free(s->liveness.seen_lines.slots); free(s->liveness.seen_effects.slots); free(s->liveness.seen_call_ids.slots);
    memset(&s->liveness, 0, sizeof(s->liveness));
}
void bs_agent_liveness_on_step(AgentSession *s) { if (s) s->liveness.did_agent_step = true; }
bool bs_agent_liveness_record_tool(AgentSession *s, const char *cid, const char *name, const char *args, const char *out, size_t out_len, int rc) {
    if (!s) return false;
    LivenessGov *lv = &s->liveness; bool prog = false;
    if (rc == 0 && lv_is_mutating_tool(name, args)) {
        const char *a = args ? args : ""; size_t nl = strlen(name), al = strlen(a);
        uint64_t h = lv_fnv1a(name, nl); h ^= (unsigned char)':'; h *= 1099511628211ULL;
        for (size_t i = 0; i < al; i++) { h ^= (unsigned char)a[i]; h *= 1099511628211ULL; }
        if (lv_hset_insert(&lv->seen_effects, h, 4096)) prog = true;
    }
    if (cid && *cid && lv_hset_insert(&lv->seen_call_ids, lv_fnv1a(cid, strlen(cid)), 4096) && out && out_len > 0) {
        size_t tot_l = 0, nov_l = 0, nov_c = 0;
        for (size_t i = 0; i < out_len; ) {
            size_t j = i; while (j < out_len && out[j] != '\n') j++;
            size_t ll = j - i; while (ll > 0 && out[i + ll - 1] == '\r') ll--;
            if (ll > 0) { tot_l++; if (lv_hset_insert(&lv->seen_lines, lv_fnv1a(out + i, ll), 65536)) { nov_l++; nov_c += ll; } }
            i = (j < out_len) ? j + 1 : out_len;
        }
        if (tot_l > 0 && nov_c >= 64 && nov_l * 10 >= tot_l) prog = true;
    }
    if (prog) { lv->last_progress_epoch = lv->compact_epoch; lv->consec_compactions = 0; }
    return prog;
}
int bs_agent_liveness_on_compact(AgentSession *s) {
    if (!s) return 0;
    LivenessGov *lv = &s->liveness;
    lv->consec_compactions++;
    if (lv->did_agent_step || lv->compact_epoch == 0) { lv->compact_epoch++; lv->did_agent_step = false; }
    if (lv->compact_epoch - lv->last_progress_epoch >= BS_LIVENESS_K) {
        lv->tripped = true; snprintf(s->last_err, sizeof(s->last_err), "Compaction livelock stopped (C4): %u compaction epochs without new external progress (working set exceeds compactThreshold headroom above floor)", (unsigned)(lv->compact_epoch - lv->last_progress_epoch)); return BS_COMPACT_LIVELOCK;
    }
    if (lv->consec_compactions >= BS_LIVENESS_Q_MAX) {
        lv->tripped = true; snprintf(s->last_err, sizeof(s->last_err), "Compaction livelock stopped (C4): %u consecutive compactions without an intervening agent turn or progress (working set exceeds compactThreshold headroom above floor)", (unsigned)lv->consec_compactions); return BS_COMPACT_LIVELOCK;
    }
    return 0;
}
