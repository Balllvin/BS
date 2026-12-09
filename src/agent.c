#include "bs.h"

static void jstr_q(Buf *b, const char *s, size_t n) {
    buf_push_c(b, '"');
    json_escape_append(b, s ? s : "", n);
    buf_push_c(b, '"');
}

static void emit_ev(const AgentSession *s, const char *kind, const char *text,
                    const char *tool, const LiveStats *st, bool ok) {
    if (!s || !s->ev_cb) return;
    AgentUiEvent ev = { kind, text, tool, st, ok };
    s->ev_cb(&ev, s->ev_ctx);
}

static char **copy_str_arr(char *const *src, size_t n) {
    if (!src || !n) return NULL;
    char **dst = (char **)calloc(n, sizeof(char *));
    for (size_t i = 0; i < n; i++) dst[i] = bs_strdup(src[i]);
    return dst;
}

static void copy_cfg_overrides(BsConfig *dst, const BsConfig *src, const char *cwd) {
    config_init_defaults(dst);
    config_load(dst, cwd, true);
    if (!src) return;
    struct { char **d; const char *s; } strs[] = {
        { &dst->provider, src->provider }, { &dst->model, src->model },
        { &dst->mode, src->mode }, { &dst->effort, src->effort },
        { &dst->vision_model, src->vision_model }, { &dst->model_variant, src->model_variant },
        { &dst->harness_mode, src->harness_mode }, { &dst->sandbox, src->sandbox },
        { &dst->rules, src->rules }, { &dst->web_model, src->web_model },
    };
    for (size_t i = 0; i < sizeof(strs) / sizeof(strs[0]); i++) {
        if (strs[i].s) { free(*strs[i].d); *strs[i].d = bs_strdup(strs[i].s); }
    }
    dst->agents_skills = src->agents_skills;
    dst->tool_network = src->tool_network;
    dst->team = src->team;
    dst->plan_mode = src->plan_mode;
    dst->show_thinking = src->show_thinking;
    dst->remember_tool_approvals = src->remember_tool_approvals;
    dst->update_check = src->update_check;
    if (src->web_tools >= 0) dst->web_tools = src->web_tools;
    if (src->max_agents) dst->max_agents = src->max_agents;
    if (src->max_subagents) dst->max_subagents = src->max_subagents;
    if (src->max_steps) dst->max_steps = src->max_steps;
    if (src->max_repeat_tool_calls) dst->max_repeat_tool_calls = src->max_repeat_tool_calls;
    if (src->compact_threshold) dst->compact_threshold = src->compact_threshold;
    if (src->kv_cache_ttl) dst->kv_cache_ttl = src->kv_cache_ttl;
    if (src->n_allow_rules) {
        str_list_free(dst->allow_rules, dst->n_allow_rules);
        dst->allow_rules = copy_str_arr(src->allow_rules, src->n_allow_rules);
        dst->n_allow_rules = src->n_allow_rules;
    }
    if (src->n_deny_rules) {
        str_list_free(dst->deny_rules, dst->n_deny_rules);
        dst->deny_rules = copy_str_arr(src->deny_rules, src->n_deny_rules);
        dst->n_deny_rules = src->n_deny_rules;
    }
}

static void *xrealloc(void *p, size_t sz) {
    void *np = realloc(p, sz);
    if (!np) abort();
    return np;
}

static void history_push(AgentSession *s, const char *json_msg) {
    if (!s || !json_msg) return;
    if (s->n_history == s->cap_history) {
        s->cap_history = s->cap_history ? s->cap_history * 2 : 32;
        s->history = (char **)xrealloc(s->history, s->cap_history * sizeof(char *));
    }
    s->history[s->n_history++] = bs_strdup(json_msg);
}

static void history_clear(AgentSession *s) {
    for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history);
    s->history = NULL; s->n_history = 0; s->cap_history = 0;
}

static void extract_text_content(const Json *val, Buf *out) {
    if (!val) return;
    if (val->kind == J_STR) { buf_push(out, val->u.str.s, val->u.str.len); return; }
    if (val->kind != J_ARR) return;
    for (size_t i = 0; i < val->u.arr.len; i++) {
        const Json *it = val->u.arr.items[i];
        if (!it || it->kind != J_OBJ) continue;
        const char *tp = json_str(it, "type", "");
        if (!strcmp(tp, "text") || !strcmp(tp, "input_text") || !strcmp(tp, "output_text")) {
            const char *t = json_str(it, "text", NULL);
            if (t) { if (out->len) buf_push_c(out, '\n'); buf_puts(out, t); }
        }
    }
}

static int resume_line_cb(const char *line, size_t len, void *vctx) {
    AgentSession *s = (AgentSession *)vctx;
    Arena a; arena_init(&a, 4096);
    Json *ev = json_parse(&a, line, len, NULL, 0);
    if (!ev || ev->kind != J_OBJ) { arena_free(&a); return 0; }
    int64_t seq = json_i64(ev, "seq", -1);
    if (seq >= 0 && (uint64_t)seq >= s->seq) s->seq = (uint64_t)seq + 1;
    const char *tp = json_str(ev, "type", "");
    const Json *data = json_get(ev, "data");

    if (!strcmp(tp, "session/compact")) {
        history_clear(s);
        const char *sum = json_str(data, "summary", "");
        if (*sum) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"user\",\"content\":");
            Buf msg; buf_init(&msg);
            buf_printf(&msg, "[Previous conversation summary]\n%s", sum);
            jstr_q(&b, msg.data, msg.len);
            buf_push_c(&b, '}');
            history_push(s, b.data);
            buf_free(&msg); buf_free(&b);
        }
    } else if (!strcmp(tp, "turn/end")) {
        s->turns++;
    } else if (!strcmp(tp, "user/message")) {
        const Json *msg = json_get(data, "message");
        const Json *uc = json_get(data, "content");
        if (!uc && msg) uc = json_get(msg, "content");
        Buf txt; buf_init(&txt);
        extract_text_content(uc, &txt);
        if (txt.len) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"user\",\"content\":");
            jstr_q(&b, txt.data, txt.len);
            buf_push_c(&b, '}');
            history_push(s, b.data);
            buf_free(&b);
        }
        buf_free(&txt);
    } else if (!strcmp(tp, "assistant/message")) {
        const Json *usage = json_get(data, "usage");
        if (usage) {
            s->total_in += (uint64_t)json_i64(usage, "inputTokens", 0);
            s->total_out += (uint64_t)json_i64(usage, "outputTokens", 0);
        }
        const Json *msg = json_get(data, "message");
        Buf txt; buf_init(&txt);
        extract_text_content(json_get(msg, "content"), &txt);
        Json *tcs = json_get(msg, "tool_calls");
        Json *items = json_get(msg, "content");
        Buf tcb; buf_init(&tcb);
        if (tcs && tcs->kind == J_ARR && tcs->u.arr.len) {
            json_write(&tcb, tcs);
        } else if (items && items->kind == J_ARR) {
            Json *arr = json_new_arr(&a);
            for (size_t i = 0; i < items->u.arr.len; i++) {
                Json *it = items->u.arr.items[i];
                const char *ct = json_str(it, "type", "");
                if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
                    const char *id = json_str(it, "id", json_str(it, "callId", "call_0"));
                    const char *nm = json_str(it, "name", json_str(it, "toolName", ""));
                    Json *av = json_get(it, "arguments");
                    if (!av) av = json_get(it, "input");
                    Buf ab; buf_init(&ab);
                    if (av && av->kind == J_STR) buf_puts(&ab, av->u.str.s);
                    else if (av) json_write(&ab, av);
                    else buf_puts(&ab, "{}");
                    if (*nm) {
                        Json *tc = json_new_obj(&a), *fn = json_new_obj(&a);
                        json_obj_set(&a, fn, "name", json_new_str(&a, nm));
                        json_obj_set(&a, fn, "arguments", json_new_str(&a, ab.data));
                        json_obj_set(&a, tc, "id", json_new_str(&a, id));
                        json_obj_set(&a, tc, "type", json_new_str(&a, "function"));
                        json_obj_set(&a, tc, "function", fn);
                        json_arr_push(&a, arr, tc);
                    }
                    buf_free(&ab);
                }
            }
            if (arr->u.arr.len) json_write(&tcb, arr);
        }
        if (txt.len || tcb.len) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"assistant\",\"content\":");
            jstr_q(&b, txt.data ? txt.data : "", txt.len);
            if (tcb.len) { buf_puts(&b, ",\"tool_calls\":"); buf_push(&b, tcb.data, tcb.len); }
            buf_push_c(&b, '}');
            history_push(s, b.data);
            buf_free(&b);
        }
        buf_free(&txt); buf_free(&tcb);
    } else if (!strcmp(tp, "tool/result")) {
        const Json *msg = json_get(data, "message");
        const char *tid = json_str(msg, "toolCallId", json_str(msg, "tool_call_id", "call_0"));
        Buf txt; buf_init(&txt);
        extract_text_content(json_get(msg, "content"), &txt);
        Buf b; buf_init(&b);
        buf_puts(&b, "{\"role\":\"tool\",\"tool_call_id\":");
        jstr_q(&b, tid, strlen(tid));
        buf_puts(&b, ",\"content\":");
        jstr_q(&b, txt.data ? txt.data : "", txt.len);
        buf_push_c(&b, '}');
        history_push(s, b.data);
        buf_free(&txt); buf_free(&b);
    }
    arena_free(&a);
    return 0;
}

int load_image_attachment(const char *path, ImageAttachment *out, char *err, size_t err_cap) {
    if (!path || !out) return -1;
    memset(out, 0, sizeof(*out));
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        if (err) snprintf(err, err_cap, "image not found: %s", path);
        return -1;
    }
    if (st.st_size <= 0 || st.st_size > 8 * 1024 * 1024) {
        if (err) snprintf(err, err_cap, "image size invalid (max 8 MB): %s", path);
        return -1;
    }
    Buf raw; buf_init(&raw);
    if (read_file_buf(path, 8 * 1024 * 1024 + 1, &raw) != 0) {
        buf_free(&raw);
        if (err) snprintf(err, err_cap, "failed to read image: %s", path);
        return -1;
    }
    const uint8_t *u = (const uint8_t *)raw.data;
    const char *mime = NULL;
    if (raw.len >= 8 && !memcmp(u, "\x89PNG\r\n\x1a\n", 8)) mime = "image/png";
    else if (raw.len >= 3 && u[0] == 0xFF && u[1] == 0xD8 && u[2] == 0xFF) mime = "image/jpeg";
    else if (raw.len >= 6 && (!memcmp(u, "GIF87a", 6) || !memcmp(u, "GIF89a", 6))) mime = "image/gif";
    else if (raw.len >= 12 && !memcmp(u, "RIFF", 4) && !memcmp(u + 8, "WEBP", 4)) mime = "image/webp";
    if (!mime) {
        buf_free(&raw);
        if (err) snprintf(err, err_cap, "unsupported image format (PNG/JPEG/GIF/WebP only): %s", path);
        return -1;
    }
    Buf b64; buf_init(&b64);
    b64_encode(u, raw.len, &b64);
    buf_free(&raw);
    out->path = bs_strdup(path);
    out->mime = bs_strdup(mime);
    out->b64 = buf_take(&b64, NULL);
    return 0;
}

void image_attachment_free(ImageAttachment *img) {
    if (!img) return;
    free(img->path); free(img->mime); free(img->b64);
    memset(img, 0, sizeof(*img));
}

void agent_refresh_route(AgentSession *s) {
    tunnel_mgr_close(s->tunnel_mgr);
    s->tunnel_mgr = NULL;
    s->active_base_url[0] = '\0';
    s->active_pin[0] = '\0';
    snprintf(s->transport, sizeof(s->transport), "direct");
    s->tunnel_mgr = tunnel_mgr_open(&s->cfg, s->provider,
                                    s->active_base_url, sizeof(s->active_base_url),
                                    s->active_pin, sizeof(s->active_pin),
                                    s->transport, sizeof(s->transport));
    if (!s->active_base_url[0]) {
        base_url_for_provider(&s->cfg, s->provider, s->active_base_url, sizeof(s->active_base_url));
    }
}

static int agent_start_inner(AgentSession *s, const BsConfig *cfg, const char *cwd,
                             const char *resume_query, bool continue_latest, bool no_session,
                             int depth, const char *parent_sid, const HiddenPaths *shared_hp,
                             McpClient **shared_mcp_c, size_t n_mcp_c,
                             McpTool *shared_mcp_t, size_t n_mcp_t) {
    memset(s, 0, sizeof(*s));
    char cbuf[PATH_MAX];
    if (!cwd || !*cwd) { if (!getcwd(cbuf, sizeof(cbuf))) snprintf(cbuf, sizeof(cbuf), "."); cwd = cbuf; }
    normalize_lexical_path(cwd, s->tctx.cwd, sizeof(s->tctx.cwd));
    copy_cfg_overrides(&s->cfg, cfg, s->tctx.cwd);
    s->tctx.cfg = &s->cfg;
    s->tctx.subagent_depth = depth;

    split_model_target(s->cfg.model, s->cfg.provider, s->provider, sizeof(s->provider),
                       s->model, sizeof(s->model));
    if (s->cfg.effort && s->cfg.effort[0]) snprintf(s->effort, sizeof(s->effort), "%s", s->cfg.effort);
    if (s->cfg.model_variant && s->cfg.model_variant[0]) snprintf(s->variant, sizeof(s->variant), "%s", s->cfg.model_variant);

    bool strict = false;
    s->tctx.mode = parse_mode_id(s->cfg.mode, NULL);
    if (!s->cfg.plan_mode && s->tctx.mode == MODE_PLAN) s->tctx.mode = MODE_ASK;
    s->tctx.sandbox = resolve_sandbox_preset(s->cfg.sandbox, s->tctx.mode, &strict);
    s->tctx.allow_net = s->cfg.tool_network && !strict;
    s->tctx.web_enabled = !strict && ((s->cfg.web_tools < 0) ? (!strcmp(s->provider, "openrouter")) : (s->cfg.web_tools > 0));
    s->no_session = no_session;

    if (shared_hp) {
        s->tctx.hidden = *shared_hp; /* borrowed; owns_mcp tracks borrowed flags too via subagent_depth > 0 */
    } else {
        hidden_paths_build(s->tctx.cwd, &s->tctx.hidden);
    }

    if (depth == 0) {
        sweep_kv_cache(s->cfg.kv_cache_ttl);
        if (s->cfg.n_mcp_servers > 0) {
            s->tctx.mcp_clients = (McpClient **)calloc(s->cfg.n_mcp_servers, sizeof(McpClient *));
            for (size_t i = 0; i < s->cfg.n_mcp_servers; i++) {
                if (!s->cfg.mcp_servers[i].enabled) continue;
                McpClient *mc = mcp_connect(&s->cfg.mcp_servers[i], 5000);
                if (!mc) continue;
                s->tctx.mcp_clients[s->tctx.n_mcp_clients++] = mc;
                McpTool *mt = NULL; size_t n_mt = 0;
                if (mcp_list_tools(mc, s->cfg.mcp_servers[i].name, &mt, &n_mt) == 0 && n_mt > 0) {
                    s->tctx.mcp_tools = (McpTool *)realloc(s->tctx.mcp_tools,
                                                           (s->tctx.n_mcp_tools + n_mt) * sizeof(McpTool));
                    memcpy(s->tctx.mcp_tools + s->tctx.n_mcp_tools, mt, n_mt * sizeof(McpTool));
                    s->tctx.n_mcp_tools += n_mt;
                    free(mt);
                }
            }
            s->tctx.owns_mcp = true;
        }
    } else {
        s->tctx.mcp_clients = shared_mcp_c;
        s->tctx.n_mcp_clients = n_mcp_c;
        s->tctx.mcp_tools = shared_mcp_t;
        s->tctx.n_mcp_tools = n_mcp_t;
        s->tctx.owns_mcp = false;
    }

    agent_refresh_route(s);

    if (!no_session && depth == 0 && (continue_latest || (resume_query && *resume_query))) {
        SessionMeta meta;
        if (session_find(continue_latest ? "last" : resume_query, s->tctx.cwd, &meta) == 0) {
            snprintf(s->session_id, sizeof(s->session_id), "%s", meta.id);
            snprintf(s->session_file, sizeof(s->session_file), "%s", meta.file);
            struct stat cwd_st;
            if (meta.cwd[0] && stat(meta.cwd, &cwd_st) != 0) {
                if (session_reanchor_cwd(meta.file, s->tctx.cwd, NULL) == 0) {
                    SessionMeta moved;
                    if (session_find(meta.id, s->tctx.cwd, &moved) == 0)
                        snprintf(s->session_file, sizeof(s->session_file), "%s", moved.file);
                }
            }
            s->seq = 4;
            session_stream_events(s->session_file, resume_line_cb, s);
        } else if (resume_query && *resume_query) {
            fprintf(stderr, "bscode: session not found: %s\n", resume_query);
            agent_shutdown(s);
            return -1;
        }
    }

    if (!s->session_id[0]) {
        gen_uuid_v4(s->session_id);
        s->seq = 4;
    }
    s->tctx.session_id = bs_strdup(s->session_id);
    return 0;
}

int agent_start(AgentSession *s, const BsConfig *cfg, const char *cwd,
                const char *resume_query, bool continue_latest, bool no_session) {
    return agent_start_inner(s, cfg, cwd, resume_query, continue_latest, no_session,
                             0, NULL, NULL, NULL, 0, NULL, 0);
}

void agent_shutdown(AgentSession *s) {
    if (!s) return;
    if (s->tctx.ptc_runner) { ptc_stop(s->tctx.ptc_runner); s->tctx.ptc_runner = NULL; }
    if (s->tctx.owns_mcp) {
        for (size_t i = 0; i < s->tctx.n_mcp_clients; i++) mcp_disconnect(s->tctx.mcp_clients[i]);
        free(s->tctx.mcp_clients);
        mcp_tools_free(s->tctx.mcp_tools, s->tctx.n_mcp_tools);
    }
    if (s->tctx.subagent_depth == 0) hidden_paths_free(&s->tctx.hidden);
    str_list_free(s->tctx.session_allows, s->tctx.n_session_allows);
    free(s->tctx.todos_json);
    free(s->tctx.session_id);
    tunnel_mgr_close(s->tunnel_mgr);
    history_clear(s);
    free(s->extra_rules);
    free(s->allowed_tools_csv);
    free(s->disallowed_tools_csv);
    config_free(&s->cfg);
    memset(s, 0, sizeof(*s));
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

static bool tool_allowed(const AgentSession *s, const char *name) {
    if (csv_contains(s->disallowed_tools_csv, name)) return false;
    if (s->allowed_tools_csv && *s->allowed_tools_csv) return csv_contains(s->allowed_tools_csv, name);
    return true;
}

static void build_system_prompt(const AgentSession *s, Buf *out) {
    buf_printf(out, "You are BS (`bscode` %s), a terminal coding agent. Working directory: %s\n"
                    "Mode: %s | Sandbox: %s | Network: %s\n"
                    "Be concise, verify edits with real commands/tests, and never fabricate file paths or outputs.\n",
               BS_VERSION, s->tctx.cwd, mode_id_name(s->tctx.mode),
               sandbox_preset_name(s->tctx.sandbox), s->tctx.allow_net ? "allowed" : "blocked");
    if (s->tctx.mode == MODE_PLAN) {
        buf_puts(out, "\nPLAN MODE ACTIVE: Read-only exploration only. Do NOT modify files or run mutating commands. Present a concise verified plan.\n");
    }
    if (s->cfg.rules && s->cfg.rules[0]) buf_printf(out, "\nUser rules:\n%s\n", s->cfg.rules);
    if (s->extra_rules && s->extra_rules[0]) buf_printf(out, "\nAdditional instructions:\n%s\n", s->extra_rules);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    if (discover_skills(s->tctx.cwd, s->cfg.agents_skills, &sk, &n_sk) == 0 && n_sk > 0) {
        buf_puts(out, "\nAvailable skills (load via `skill` tool):\n");
        for (size_t i = 0; i < n_sk; i++) buf_printf(out, "- %s: %s\n", sk[i].name, sk[i].description);
        free_skills(sk, n_sk);
    }
}

static void build_tools_array(const AgentSession *s, bool inc_ptc, bool inc_sub, Buf *out) {
    Buf base; buf_init(&base);
    builtin_tool_schemas(&s->tctx, inc_ptc, inc_sub, &base);
    /* Filter allowed/disallowed and splice in MCP tools */
    Arena a; arena_init(&a, 8192);
    Json *arr = json_parse(&a, base.data, base.len, NULL, 0);
    buf_free(&base);
    Json *final = json_new_arr(&a);
    if (arr && arr->kind == J_ARR) {
        for (size_t i = 0; i < arr->u.arr.len; i++) {
            Json *fn = json_get(arr->u.arr.items[i], "function");
            const char *nm = json_str(fn, "name", "");
            if (*nm && tool_allowed(s, nm)) json_arr_push(&a, final, arr->u.arr.items[i]);
        }
    }
    for (size_t i = 0; i < s->tctx.n_mcp_tools; i++) {
        const McpTool *mt = &s->tctx.mcp_tools[i];
        if (!tool_allowed(s, mt->name)) continue;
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

static void append_session_str(AgentSession *s, const char *type, const char *data_json) {
    if (s->no_session) return;
    if (!s->session_file[0] && s->session_id[0]) {
        session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model,
                            mode_id_name(s->tctx.mode),
                            s->tctx.subagent_depth > 0 ? "subagent" : NULL, NULL,
                            (size_t)s->tctx.subagent_depth,
                            s->session_file, sizeof(s->session_file));
    }
    if (!s->session_file[0]) return;
    session_append_event(s->session_file, s->seq++, type, data_json);
}

typedef struct {
    AgentSession *parent;
    int depth;
} SubagentCtx;

static int run_subagent_tool(AgentSession *s, const char *args_json, Buf *out) {
    Arena a; arena_init(&a, 2048);
    Json *args = json_parse(&a, args_json, strlen(args_json), NULL, 0);
    const char *prompt = json_str(args, "prompt", json_str(args, "task", ""));
    if (!*prompt) { arena_free(&a); buf_puts(out, "subagent error: missing prompt"); return -1; }
    const char *role_model = json_str(args, "model", NULL);
    const char *role_eff = json_str(args, "effort", NULL);

    AgentSession child;
    if (agent_start_inner(&child, &s->cfg, s->tctx.cwd, NULL, false, false,
                          s->tctx.subagent_depth + 1, s->session_id, &s->tctx.hidden,
                          s->tctx.mcp_clients, s->tctx.n_mcp_clients,
                          s->tctx.mcp_tools, s->tctx.n_mcp_tools) != 0) {
        arena_free(&a);
        buf_puts(out, "subagent error: failed to start child session");
        return -1;
    }
    child.tctx.approve_cb = s->tctx.approve_cb;
    child.tctx.approve_ctx = s->tctx.approve_ctx;
    child.tctx.cancel_flag = s->tctx.cancel_flag;
    child.disable_web_search = s->disable_web_search;
    if (role_model && *role_model) {
        split_model_target(role_model, s->provider, child.provider, sizeof(child.provider),
                           child.model, sizeof(child.model));
        agent_refresh_route(&child);
    } else if (s->cfg.subagent_model && *s->cfg.subagent_model &&
               s->cfg.subagent_model_mode && !strcmp(s->cfg.subagent_model_mode, "fixed")) {
        split_model_target(s->cfg.subagent_model, s->provider, child.provider, sizeof(child.provider),
                           child.model, sizeof(child.model));
        agent_refresh_route(&child);
    }
    if (role_eff && *role_eff) snprintf(child.effort, sizeof(child.effort), "%s", role_eff);
    else if (s->cfg.subagent_effort && *s->cfg.subagent_effort &&
             s->cfg.subagent_effort_mode && !strcmp(s->cfg.subagent_effort_mode, "fixed"))
        snprintf(child.effort, sizeof(child.effort), "%s", s->cfg.subagent_effort);

    LlmErrorCode ec = LLM_OK;
    int rc = agent_run_turn(&child, prompt, NULL, 0, out, &ec);
    if (child.any_declined) s->any_declined = true;
    s->total_in += child.total_in;
    s->total_out += child.total_out;
    agent_shutdown(&child);
    arena_free(&a);
    return rc;
}

static int ptc_bridge_cb(const char *name, const char *args_json, Buf *out, void *ctx);

static int dispatch_tool_unified(AgentSession *s, const char *name, const char *args_json,
                                 Buf *out, bool *out_declined) {
    if (out_declined) *out_declined = false;
    if (!tool_allowed(s, name)) {
        buf_printf(out, "tool disabled: %s", name);
        return -1;
    }
    if (!strncmp(name, "mcp__", 5)) {
        const char *rest = name + 5;
        const char *sep = strstr(rest, "__");
        if (sep) {
            for (size_t i = 0; i < s->tctx.n_mcp_tools; i++) {
                if (!strcmp(s->tctx.mcp_tools[i].name, name)) {
                    size_t srv_len = (size_t)(sep - rest);
                    size_t ci = 0;
                    for (size_t k = 0; k < s->cfg.n_mcp_servers && ci < s->tctx.n_mcp_clients; k++) {
                        if (!s->cfg.mcp_servers[k].enabled) continue;
                        if (strlen(s->cfg.mcp_servers[k].name) == srv_len &&
                            !memcmp(s->cfg.mcp_servers[k].name, rest, srv_len)) {
                            return mcp_call_tool(s->tctx.mcp_clients[ci], sep + 2, args_json, out);
                        }
                        ci++;
                    }
                }
            }
        }
        buf_printf(out, "unknown MCP tool: %s", name);
        return -1;
    }
    if (!strcmp(name, "subagent") || !strncmp(name, "subagent_", 9)) {
        if (s->tctx.subagent_depth >= 3 || s->cfg.max_agents == 1 || !s->cfg.team) {
            buf_puts(out, "subagent delegation disabled at this depth or max_agents=1");
            return -1;
        }
        return run_subagent_tool(s, args_json, out);
    }
    if (!strcmp(name, "run_code")) {
        Arena a; arena_init(&a, 2048);
        Json *v = json_parse(&a, args_json, strlen(args_json), NULL, 0);
        const char *code = json_str(v, "code", "");
        if (!*code) { arena_free(&a); buf_puts(out, "run_code: missing code"); return -1; }
        if (!s->tctx.ptc_runner) s->tctx.ptc_runner = ptc_start(s->tctx.cwd, ptc_bridge_cb, s);
        int rc = s->tctx.ptc_runner ? ptc_run(s->tctx.ptc_runner, code, 120000, out) : -1;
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

typedef struct {
    AgentSession *s;
    bool stream_printed;
} LlmUiCtx;

static void on_llm_delta(const char *kind, const char *delta, const LiveStats *st, void *ctx) {
    LlmUiCtx *uc = (LlmUiCtx *)ctx;
    if (st && st->has_stats) {
        uc->s->last_stats = *st;
        emit_ev(uc->s, "stats", NULL, NULL, st, true);
    }
    if (delta && *delta && (!strcmp(kind, "delta") || !strcmp(kind, "thinking"))) {
        emit_ev(uc->s, kind, delta, NULL, st, true);
    }
}

static size_t estimate_history_tokens(const AgentSession *s) {
    size_t chars = 0;
    for (size_t i = 0; i < s->n_history; i++) chars += strlen(s->history[i]);
    return chars / 4;
}

int agent_compact(AgentSession *s) {
    if (!s || s->n_history <= 4) return 0;
    size_t keep = 4, cut = s->n_history - keep;
    Buf sum_prompt; buf_init(&sum_prompt);
    buf_puts(&sum_prompt, "Summarize this conversation concisely, preserving key files, decisions, commands, and errors:\n");
    for (size_t i = 0; i < cut; i++) {
        size_t l = strlen(s->history[i]);
        if (l > 1200) l = 1200;
        buf_push(&sum_prompt, s->history[i], l);
        buf_push_c(&sum_prompt, '\n');
    }
    Buf user_j; buf_init(&user_j);
    buf_puts(&user_j, "{\"role\":\"user\",\"content\":");
    jstr_q(&user_j, sum_prompt.data, sum_prompt.len);
    buf_push_c(&user_j, '}');
    buf_free(&sum_prompt);

    char *msgs[1] = { user_j.data };
    char *key = get_api_key(&s->cfg, s->provider);
    const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(s->provider);
    ChatResponse resp;
    int rc = llm_stream_chat(&s->cfg, s->provider, s->model, s->active_base_url, key, api,
                             s->active_pin[0] ? s->active_pin : NULL,
                             "You are a concise summarizer.", msgs, 1, NULL, "", "",
                             s->tctx.cancel_flag, NULL, NULL, &resp);
    free(key); buf_free(&user_j);

    Buf summary; buf_init(&summary);
    if (rc == 0 && resp.text.len) buf_push(&summary, resp.text.data, resp.text.len);
    else buf_printf(&summary, "Compacted %zu earlier messages in %s.", cut, s->tctx.cwd);
    chat_response_free(&resp);

    Buf new_first; buf_init(&new_first);
    buf_puts(&new_first, "{\"role\":\"user\",\"content\":");
    Buf wrapped; buf_init(&wrapped);
    buf_printf(&wrapped, "[Compacted context]\n%s", summary.data);
    jstr_q(&new_first, wrapped.data, wrapped.len);
    buf_push_c(&new_first, '}');
    buf_free(&wrapped);

    for (size_t i = 0; i < cut; i++) free(s->history[i]);
    s->history[0] = buf_take(&new_first, NULL);
    memmove(&s->history[1], &s->history[cut], keep * sizeof(char *));
    s->n_history = 1 + keep;

    Buf evd; buf_init(&evd);
    buf_puts(&evd, "{\"summary\":");
    jstr_q(&evd, summary.data, summary.len);
    buf_push_c(&evd, '}');
    append_session_str(s, "session/compact", evd.data);
    buf_free(&evd); buf_free(&summary);
    return 0;
}

int agent_run_turn(AgentSession *s, const char *prompt,
                   const ImageAttachment *imgs, size_t n_imgs,
                   Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) return -1;

    char run_prov[64], run_model[160], run_base[512], run_pin[65];
    snprintf(run_prov, sizeof(run_prov), "%s", s->provider);
    snprintf(run_model, sizeof(run_model), "%s", s->model);
    snprintf(run_base, sizeof(run_base), "%s", s->active_base_url);
    snprintf(run_pin, sizeof(run_pin), "%s", s->active_pin);

    if (n_imgs > 0 && !model_supports_vision(&s->cfg, run_prov, run_model)) {
        if (s->cfg.vision_model && s->cfg.vision_model[0]) {
            split_model_target(s->cfg.vision_model, s->provider, run_prov, sizeof(run_prov),
                               run_model, sizeof(run_model));
            base_url_for_provider(&s->cfg, run_prov, run_base, sizeof(run_base));
            run_pin[0] = '\0';
        } else {
            if (out_code) *out_code = LLM_NO_IMAGE_INPUT;
            emit_ev(s, "error", "selected model does not support image input", NULL, NULL, false);
            return -1;
        }
    }

    size_t turn_num = s->turns + 1;
    Buf ts_ev; buf_init(&ts_ev);
    buf_printf(&ts_ev, "{\"turn\":%zu}", turn_num);
    append_session_str(s, "turn/start", ts_ev.data);
    buf_free(&ts_ev);

    Buf user_msg; buf_init(&user_msg);
    if (n_imgs == 0) {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":");
        jstr_q(&user_msg, prompt, strlen(prompt));
        buf_push_c(&user_msg, '}');
    } else {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":");
        jstr_q(&user_msg, prompt, strlen(prompt));
        buf_push_c(&user_msg, '}');
        for (size_t i = 0; i < n_imgs; i++) {
            buf_puts(&user_msg, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:");
            buf_puts(&user_msg, imgs[i].mime);
            buf_puts(&user_msg, ";base64,");
            buf_puts(&user_msg, imgs[i].b64);
            buf_puts(&user_msg, "\"}}");
        }
        buf_puts(&user_msg, "]}");
    }
    history_push(s, user_msg.data);
    char *user_msg_ptr = s->history[s->n_history - 1];
    buf_free(&user_msg);

    /* Canonical DSH v4 user/message event */
    Buf ev_u; buf_init(&ev_u);
    buf_printf(&ev_u, "{\"turn\":%zu,\"source\":{\"kind\":\"user\"},\"content\":", turn_num);
    jstr_q(&ev_u, prompt, strlen(prompt));
    buf_push_c(&ev_u, '}');
    append_session_str(s, "user/message", ev_u.data);
    buf_free(&ev_u);

    Buf sys; buf_init(&sys);
    build_system_prompt(s, &sys);
    bool inc_ptc = s->cfg.harness_mode && !strcmp(s->cfg.harness_mode, "ptc");
    bool inc_sub = s->tctx.subagent_depth < 3 && s->cfg.max_agents != 1 && s->cfg.team;
    Buf tools_buf; buf_init(&tools_buf);
    build_tools_array(s, inc_ptc, inc_sub, &tools_buf);

    /* Wire PTC bridge lazily using agent callback */
    if (inc_ptc && !s->tctx.ptc_runner) {
        /* only started if run_code is actually invoked; see dispatch below */
    }

    size_t max_steps = s->cfg.max_steps ? s->cfg.max_steps : 200;
    size_t max_rep = s->cfg.max_repeat_tool_calls ? s->cfg.max_repeat_tool_calls : 5;
    size_t cont_budget = s->cfg.auto_continue;
    char last_call_sig[512] = "";
    size_t rep_count = 0;
    int exit_rc = 0;
    LlmErrorCode final_code = LLM_OK;

    for (size_t step = 0; step < max_steps; step++) {
        if (s->tctx.cancel_flag && *s->tctx.cancel_flag) { final_code = LLM_INTERRUPTED; exit_rc = -1; break; }

        if (s->cfg.compact_threshold > 0) {
            size_t cw = context_window_for(&s->cfg, run_prov, run_model);
            if (cw > 0 && estimate_history_tokens(s) >= (cw * s->cfg.compact_threshold) / 100) {
                agent_compact(s);
            }
        }

        const ProviderConfig *pc = config_find_provider(&s->cfg, run_prov);
        const char *api = (pc && pc->api) ? pc->api : provider_preset_api(run_prov);
        char *key = get_api_key(&s->cfg, run_prov);
        LlmUiCtx uctx = { s, false };
        ChatResponse resp;

        int lrc = llm_stream_chat(&s->cfg, run_prov, run_model, run_base, key, api,
                                  run_pin[0] ? run_pin : NULL,
                                  sys.data, s->history, s->n_history, tools_buf.data,
                                  s->effort, s->variant, s->tctx.cancel_flag,
                                  on_llm_delta, &uctx, &resp);
        /* Simple fallback chain on transient/rate-limit error when explicit fallbacks exist */
        if (lrc != 0 && (resp.err_code == LLM_RATE_LIMITED || resp.err_code == LLM_DAILY_FREE_LIMIT ||
                         resp.err_code == LLM_PROVIDER_ERROR || resp.err_code == LLM_MODEL_NOT_FOUND)) {
            for (size_t fi = 0; fi < s->cfg.n_fallback_models; fi++) {
                char fp[64], fm[160], fb[512];
                split_model_target(s->cfg.fallback_models[fi], run_prov, fp, sizeof(fp), fm, sizeof(fm));
                base_url_for_provider(&s->cfg, fp, fb, sizeof(fb));
                char *fk = get_api_key(&s->cfg, fp);
                const ProviderConfig *fpc = config_find_provider(&s->cfg, fp);
                const char *fapi = (fpc && fpc->api) ? fpc->api : provider_preset_api(fp);
                chat_response_free(&resp);
                lrc = llm_stream_chat(&s->cfg, fp, fm, fb, fk, fapi, NULL,
                                      sys.data, s->history, s->n_history, tools_buf.data,
                                      s->effort, s->variant, s->tctx.cancel_flag,
                                      on_llm_delta, &uctx, &resp);
                free(fk);
                if (lrc == 0) {
                    snprintf(run_prov, sizeof(run_prov), "%s", fp);
                    snprintf(run_model, sizeof(run_model), "%s", fm);
                    snprintf(run_base, sizeof(run_base), "%s", fb);
                    run_pin[0] = '\0';
                    break;
                }
            }
        }
        free(key);

        if (lrc != 0 || resp.err_code != LLM_OK) {
            final_code = resp.err_code != LLM_OK ? resp.err_code : LLM_PROVIDER_ERROR;
            emit_ev(s, "error", resp.err_msg[0] ? resp.err_msg : llm_error_code_str(final_code), NULL, NULL, false);
            chat_response_free(&resp);
            exit_rc = -1;
            break;
        }

        s->total_in += resp.stats.prompt_tokens;
        s->total_out += resp.stats.completion_tokens;

        /* Record assistant message into history + session log */
        Buf amsg; buf_init(&amsg);
        buf_puts(&amsg, "{\"role\":\"assistant\",\"content\":");
        jstr_q(&amsg, resp.text.data ? resp.text.data : "", resp.text.len);
        if (resp.n_tool_calls > 0) {
            buf_puts(&amsg, ",\"tool_calls\":[");
            for (size_t i = 0; i < resp.n_tool_calls; i++) {
                if (i) buf_push_c(&amsg, ',');
                buf_puts(&amsg, "{\"id\":"); jstr_q(&amsg, resp.tool_calls[i].id, strlen(resp.tool_calls[i].id));
                buf_puts(&amsg, ",\"type\":\"function\",\"function\":{\"name\":");
                jstr_q(&amsg, resp.tool_calls[i].name, strlen(resp.tool_calls[i].name));
                buf_puts(&amsg, ",\"arguments\":");
                jstr_q(&amsg, resp.tool_calls[i].arguments ? resp.tool_calls[i].arguments : "{}",
                       resp.tool_calls[i].arguments ? strlen(resp.tool_calls[i].arguments) : 2);
                buf_puts(&amsg, "}}");
            }
            buf_push_c(&amsg, ']');
        }
        buf_push_c(&amsg, '}');
        history_push(s, amsg.data);

        Buf aev; buf_init(&aev);
        buf_printf(&aev, "{\"turn\":%zu,\"message\":{\"role\":\"assistant\",\"source\":{\"model\":", turn_num);
        jstr_q(&aev, run_model, strlen(run_model));
        buf_puts(&aev, "},\"content\":[");
        bool first_blk = true;
        if (resp.text.len) {
            buf_puts(&aev, "{\"type\":\"text\",\"text\":");
            jstr_q(&aev, resp.text.data, resp.text.len);
            buf_push_c(&aev, '}');
            first_blk = false;
        }
        for (size_t i = 0; i < resp.n_tool_calls; i++) {
            if (!first_blk) buf_push_c(&aev, ',');
            first_blk = false;
            buf_puts(&aev, "{\"type\":\"toolCall\",\"id\":");
            jstr_q(&aev, resp.tool_calls[i].id, strlen(resp.tool_calls[i].id));
            buf_puts(&aev, ",\"name\":");
            jstr_q(&aev, resp.tool_calls[i].name, strlen(resp.tool_calls[i].name));
            buf_puts(&aev, ",\"arguments\":");
            jstr_q(&aev, resp.tool_calls[i].arguments ? resp.tool_calls[i].arguments : "{}",
                   resp.tool_calls[i].arguments ? strlen(resp.tool_calls[i].arguments) : 2);
            buf_push_c(&aev, '}');
        }
        buf_printf(&aev, "]},\"usage\":{\"inputTokens\":%llu,\"outputTokens\":%llu}}",
                   (unsigned long long)resp.stats.prompt_tokens,
                   (unsigned long long)resp.stats.completion_tokens);
        append_session_str(s, "assistant/message", aev.data);
        buf_free(&aev); buf_free(&amsg);

        if (resp.n_tool_calls == 0) {
            if (out_final && resp.text.len) buf_push(out_final, resp.text.data, resp.text.len);
            if (!strcmp(resp.finish_reason, "length") && cont_budget > 0) {
                cont_budget--;
                chat_response_free(&resp);
                history_push(s, "{\"role\":\"user\",\"content\":\"Continue.\"}");
                continue;
            }
            chat_response_free(&resp);
            exit_rc = 0;
            break;
        }

        /* Execute tool calls */
        bool stop_loop = false;
        for (size_t i = 0; i < resp.n_tool_calls; i++) {
            const ToolCall *tc = &resp.tool_calls[i];
            char sig[512];
            snprintf(sig, sizeof(sig), "%s:%s", tc->name ? tc->name : "", tc->arguments ? tc->arguments : "");
            if (!strcmp(sig, last_call_sig)) {
                if (++rep_count >= max_rep) {
                    final_code = LLM_REPEATED_TOOL_CALL;
                    emit_ev(s, "error", "repeated identical tool call limit reached", tc->name, NULL, false);
                    stop_loop = true; exit_rc = -1; break;
                }
            } else {
                snprintf(last_call_sig, sizeof(last_call_sig), "%s", sig);
                rep_count = 1;
            }

            emit_ev(s, "tool_start", tc->arguments, tc->name, NULL, true);
            Buf tout; buf_init(&tout);
            bool declined = false;
            int trc = 0;
            if (!strcmp(tc->name, "run_code")) {
                if (!tool_allowed(s, "run_code")) {
                    buf_puts(&tout, "tool disabled: run_code");
                    trc = -1;
                } else {
                    if (!s->tctx.ptc_runner) s->tctx.ptc_runner = ptc_start(s->tctx.cwd, ptc_bridge_cb, s);
                    Arena pa; arena_init(&pa, 1024);
                    Json *pj = json_parse(&pa, tc->arguments ? tc->arguments : "{}", tc->arguments ? strlen(tc->arguments) : 2, NULL, 0);
                    const char *code = json_str(pj, "code", "");
                    trc = (s->tctx.ptc_runner && *code) ? ptc_run(s->tctx.ptc_runner, code, 120000, &tout) : -1;
                    if (!s->tctx.ptc_runner) buf_puts(&tout, "python3 unavailable for run_code");
                    arena_free(&pa);
                }
            } else {
                trc = dispatch_tool_unified(s, tc->name, tc->arguments ? tc->arguments : "{}", &tout, &declined);
            }
            if (declined) s->any_declined = true;
            emit_ev(s, "tool_end", tout.data, tc->name, NULL, trc == 0);

            Buf tmsg; buf_init(&tmsg);
            buf_puts(&tmsg, "{\"role\":\"tool\",\"tool_call_id\":");
            jstr_q(&tmsg, tc->id, strlen(tc->id));
            buf_puts(&tmsg, ",\"content\":");
            jstr_q(&tmsg, tout.data ? tout.data : "", tout.len);
            buf_push_c(&tmsg, '}');
            history_push(s, tmsg.data);

            Buf tev; buf_init(&tev);
            buf_puts(&tev, "{\"message\":{\"toolCallId\":");
            jstr_q(&tev, tc->id, strlen(tc->id));
            buf_puts(&tev, ",\"content\":");
            jstr_q(&tev, tout.data ? tout.data : "", tout.len);
            buf_puts(&tev, "}}");
            append_session_str(s, "tool/result", tev.data);
            buf_free(&tev); buf_free(&tmsg); buf_free(&tout);
        }
        chat_response_free(&resp);
        if (stop_loop) break;
        if (step + 1 >= max_steps) {
            final_code = LLM_MAX_STEPS;
            emit_ev(s, "error", "max_steps reached", NULL, NULL, false);
            exit_rc = -1;
        }
    }

    /* Evict raw base64 image blobs from RAM history after turn finishes (safe even after compaction) */
    if (n_imgs > 0) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == user_msg_ptr) {
                Buf slim; buf_init(&slim);
                buf_puts(&slim, "{\"role\":\"user\",\"content\":");
                jstr_q(&slim, prompt, strlen(prompt));
                buf_push_c(&slim, '}');
                free(s->history[hi]);
                s->history[hi] = buf_take(&slim, NULL);
                break;
            }
        }
    }

    s->turns++;
    Buf te_ev; buf_init(&te_ev);
    buf_printf(&te_ev, "{\"turn\":%zu,\"reason\":{\"kind\":\"%s\"}}",
               turn_num, exit_rc == 0 ? "completed" : "error");
    append_session_str(s, "turn/end", te_ev.data);
    buf_free(&te_ev);
    buf_free(&sys);
    buf_free(&tools_buf);
    if (out_code) *out_code = final_code;
    return exit_rc;
}
