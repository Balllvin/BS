#include "agent_int.h"

#if defined(__has_include)
#  if __has_include("../tools/bgjobs.h")
#    include "../tools/bgjobs.h"
#  else
#    include "bgjobs.h"
#  endif
#  if __has_include("../tools/screen.h")
#    include "../tools/screen.h"
#  else
#    include "screen.h"
#  endif
#else
#  include "../tools/bgjobs.h"
#  include "../tools/screen.h"
#endif

void bs_agent_jstr_q(Buf *b, const char *s, size_t n) {
    buf_push_c(b, '"');
    json_escape_append(b, s ? s : "", n);
    buf_push_c(b, '"');
}

void bs_agent_emit_ev(const AgentSession *s, const char *kind, const char *text,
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

typedef struct ParentSidNode {
    char sid[80];
    char psid[80];
    struct ParentSidNode *next;
} ParentSidNode;

static pthread_mutex_t g_psid_mu = PTHREAD_MUTEX_INITIALIZER;
static ParentSidNode *g_psid_head = NULL;

static void save_parent_sid(const char *sid, const char *psid) {
    ParentSidNode *nd = (ParentSidNode *)calloc(1, sizeof(*nd));
    if (!nd) return;
    snprintf(nd->sid, sizeof(nd->sid), "%s", sid);
    snprintf(nd->psid, sizeof(nd->psid), "%s", psid);
    pthread_mutex_lock(&g_psid_mu);
    nd->next = g_psid_head; g_psid_head = nd;
    pthread_mutex_unlock(&g_psid_mu);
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

void bs_agent_append_session_str(AgentSession *s, const char *type, const char *data_json) {
    if (s->no_session) return;
    if (!s->session_file[0] && s->session_id[0]) {
        char psid[80] = "";
        if (s->tctx.subagent_depth > 0) take_parent_sid(s->session_id, psid, sizeof(psid));
        session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model,
                            mode_id_name(s->tctx.mode),
                            s->tctx.subagent_depth > 0 ? "subagent" : NULL,
                            psid[0] ? psid : NULL,
                            (size_t)s->tctx.subagent_depth,
                            s->session_file, sizeof(s->session_file));
    }
    if (!s->session_file[0]) return;
    session_append_event(s->session_file, s->seq++, type, data_json);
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

void bs_agent_build_tools_array(const AgentSession *s, bool inc_ptc, bool inc_sub, Buf *out) {
    Buf base; buf_init(&base);
    builtin_tool_schemas(&s->tctx, inc_ptc, inc_sub, &base);
    Arena a; arena_init(&a, 8192);
    Json *arr = json_parse(&a, base.data, base.len, NULL, 0);
    buf_free(&base);
    Json *final = json_new_arr(&a);
    if (arr && arr->kind == J_ARR) {
        for (size_t i = 0; i < arr->u.arr.len; i++) {
            Json *fn = json_get(arr->u.arr.items[i], "function");
            const char *nm = json_str(fn, "name", "");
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

static void parse_assistant_content(Arena *a, const Json *msg, Buf *txt, Buf *think, Buf *tcb) {
    const char *rc_str = json_str(msg, "reasoning_content", NULL);
    if (rc_str && *rc_str) buf_puts(think, rc_str);

    const Json *content = json_get(msg, "content");
    const Json *tcs = json_get(msg, "tool_calls");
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
            if (*nm) {
                Json *tc = json_new_obj(a), *fn = json_new_obj(a);
                json_obj_set(a, fn, "name", json_new_str(a, nm));
                json_obj_set(a, fn, "arguments", json_new_str(a, ab.data));
                json_obj_set(a, tc, "id", json_new_str(a, id));
                json_obj_set(a, tc, "type", json_new_str(a, "function"));
                json_obj_set(a, tc, "function", fn);
                json_arr_push(a, arr, tc);
            }
            buf_free(&ab);
        }
    }
    if (arr && arr->u.arr.len) json_write(tcb, arr);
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
        bs_agent_history_clear(s);
        const char *sum = json_str(data, "summary", "");
        if (*sum) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"user\",\"content\":");
            Buf msg; buf_init(&msg);
            buf_printf(&msg, "[Previous conversation summary]\n%s", sum);
            bs_agent_jstr_q(&b, msg.data, msg.len);
            buf_push_c(&b, '}');
            bs_agent_history_push(s, b.data);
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
            bs_agent_jstr_q(&b, txt.data, txt.len);
            buf_push_c(&b, '}');
            bs_agent_history_push(s, b.data);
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
        Buf txt, think, tcb;
        buf_init(&txt); buf_init(&think); buf_init(&tcb);
        parse_assistant_content(&a, msg, &txt, &think, &tcb);
        if (txt.len || tcb.len || think.len) {
            Buf b; buf_init(&b);
            buf_puts(&b, "{\"role\":\"assistant\",\"content\":");
            bs_agent_jstr_q(&b, txt.data ? txt.data : "", txt.len);
            if (think.len) { buf_puts(&b, ",\"reasoning_content\":"); bs_agent_jstr_q(&b, think.data, think.len); }
            if (tcb.len) { buf_puts(&b, ",\"tool_calls\":"); buf_push(&b, tcb.data, tcb.len); }
            buf_push_c(&b, '}');
            bs_agent_history_push(s, b.data);
            buf_free(&b);
        }
        buf_free(&txt); buf_free(&think); buf_free(&tcb);
    } else if (!strcmp(tp, "tool/result")) {
        const Json *msg = json_get(data, "message");
        const char *tid = json_str(msg, "toolCallId", json_str(msg, "tool_call_id", "call_0"));
        Buf txt; buf_init(&txt);
        extract_text_content(json_get(msg, "content"), &txt);
        Buf b; buf_init(&b);
        buf_puts(&b, "{\"role\":\"tool\",\"tool_call_id\":");
        bs_agent_jstr_q(&b, tid, strlen(tid));
        buf_puts(&b, ",\"content\":");
        bs_agent_jstr_q(&b, txt.data ? txt.data : "", txt.len);
        buf_push_c(&b, '}');
        bs_agent_history_push(s, b.data);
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
        if (err) snprintf(err, err_cap, "attachment not found: %s", path);
        return -1;
    }
    if (st.st_size <= 0 || st.st_size > 64 * 1024 * 1024) {
        if (err) snprintf(err, err_cap, "attachment size invalid (max 64 MB): %s", path);
        return -1;
    }
    Buf raw; buf_init(&raw);
    if (read_file_buf(path, 64 * 1024 * 1024 + 1, &raw) != 0) {
        buf_free(&raw);
        if (err) snprintf(err, err_cap, "failed to read attachment: %s", path);
        return -1;
    }
    const uint8_t *u = (const uint8_t *)raw.data;
    const char *mime = NULL;
    if (raw.len >= 8 && !memcmp(u, "\x89PNG\r\n\x1a\n", 8)) mime = "image/png";
    else if (raw.len >= 3 && u[0] == 0xFF && u[1] == 0xD8 && u[2] == 0xFF) mime = "image/jpeg";
    else if (raw.len >= 6 && (!memcmp(u, "GIF87a", 6) || !memcmp(u, "GIF89a", 6))) mime = "image/gif";
    else if (raw.len >= 12 && !memcmp(u, "RIFF", 4) && !memcmp(u + 8, "WEBP", 4)) mime = "image/webp";
    else if (raw.len >= 5 && !memcmp(u, "%PDF-", 5)) mime = "application/pdf";
    if (!mime) {
        buf_free(&raw);
        if (err) snprintf(err, err_cap, "unsupported attachment format (PNG/JPEG/GIF/WebP/PDF only): %s", path);
        return -1;
    }
    if (strcmp(mime, "application/pdf") != 0 && raw.len > 32 * 1024 * 1024) {
        buf_free(&raw);
        if (err) snprintf(err, err_cap, "image size invalid (max 32 MB): %s", path);
        return -1;
    }
    Buf b64; buf_init(&b64);
    b64_encode(u, raw.len, &b64);
    buf_free(&raw);
    out->path = bs_strdup(path); out->mime = bs_strdup(mime); out->b64 = buf_take(&b64, NULL);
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
    s->active_base_url[0] = s->active_pin[0] = s->active_token[0] = '\0';
    snprintf(s->transport, sizeof(s->transport), "direct");
    s->tunnel_mgr = tunnel_mgr_open(&s->cfg, s->provider,
                                    s->active_base_url, sizeof(s->active_base_url),
                                    s->active_pin, sizeof(s->active_pin),
                                    s->active_token, sizeof(s->active_token),
                                    s->transport, sizeof(s->transport));
    if (!s->active_base_url[0])
        base_url_for_provider(&s->cfg, s->provider, s->active_base_url, sizeof(s->active_base_url));
}

int bs_agent_start_inner(AgentSession *s, const BsConfig *cfg, const char *cwd,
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
    s->tctx.web_enabled = (s->cfg.web_tools < 0) ? (!strcmp(s->provider, "openrouter")) : (s->cfg.web_tools > 0);
    s->no_session = no_session;

    if (shared_hp) s->tctx.hidden = *shared_hp;
    else hidden_paths_build(s->tctx.cwd, &s->tctx.hidden);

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
        s->tctx.mcp_clients = shared_mcp_c; s->tctx.n_mcp_clients = n_mcp_c;
        s->tctx.mcp_tools = shared_mcp_t; s->tctx.n_mcp_tools = n_mcp_t;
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
            agent_shutdown(s);
            return -1;
        }
    }

    if (!s->session_id[0]) { gen_uuid_v4(s->session_id); s->seq = 4; }
    if (depth > 0 && parent_sid && *parent_sid) save_parent_sid(s->session_id, parent_sid);
    s->tctx.session_id = bs_strdup(s->session_id);
    return 0;
}

int agent_start(AgentSession *s, const BsConfig *cfg, const char *cwd,
                const char *resume_query, bool continue_latest, bool no_session) {
    return bs_agent_start_inner(s, cfg, cwd, resume_query, continue_latest, no_session,
                                0, NULL, NULL, NULL, 0, NULL, 0);
}

void agent_shutdown(AgentSession *s) {
    if (!s) return;
    if (s->session_id[0]) take_parent_sid(s->session_id, NULL, 0);
    if (s->tctx.ptc_runner) { ptc_stop(s->tctx.ptc_runner); s->tctx.ptc_runner = NULL; }
    if (s->tctx.bg_jobs) { bg_jobs_free(s->tctx.bg_jobs); s->tctx.bg_jobs = NULL; }
    if (s->tctx.screen_mgr) { screen_mgr_free(s->tctx.screen_mgr); s->tctx.screen_mgr = NULL; }
    if (s->tctx.owns_mcp) {
        for (size_t i = 0; i < s->tctx.n_mcp_clients; i++) mcp_disconnect(s->tctx.mcp_clients[i]);
        free(s->tctx.mcp_clients);
        mcp_tools_free(s->tctx.mcp_tools, s->tctx.n_mcp_tools);
    }
    if (s->tctx.subagent_depth == 0) hidden_paths_free(&s->tctx.hidden);
    str_list_free(s->tctx.session_allows, s->tctx.n_session_allows);
    free(s->tctx.todos_json); free(s->tctx.session_id);
    tunnel_mgr_close(s->tunnel_mgr);
    bs_agent_history_clear(s);
    free(s->extra_rules); free(s->allowed_tools_csv); free(s->disallowed_tools_csv);
    config_free(&s->cfg);
    memset(s, 0, sizeof(*s));
}
