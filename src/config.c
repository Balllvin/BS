#include "bs.h"
#include <stddef.h>

#define BS_OR_CACHE_MAX_BYTES (8U * 1024U * 1024U)
#define BS_CFG_MAX_BYTES      (4U * 1024U * 1024U)

typedef struct { const char *name, *base_url, *api, *env_key; } PresetDef;
static const PresetDef PRESETS[] = {
    { "openai", "https://api.openai.com/v1", "openai-completions", "OPENAI_API_KEY" }, { "anthropic", "https://api.anthropic.com", "anthropic-messages", "ANTHROPIC_API_KEY" },
    { "groq", "https://api.groq.com/openai/v1", "openai-completions", "GROQ_API_KEY" }, { "together", "https://api.together.xyz/v1", "openai-completions", "TOGETHER_API_KEY" },
    { "deepseek", "https://api.deepseek.com/v1", "openai-completions", "DEEPSEEK_API_KEY" }, { "ollama", "http://127.0.0.1:11434/v1", "openai-completions", NULL },
    { "lmstudio", "http://127.0.0.1:1234/v1", "openai-completions", NULL },
};
typedef struct { const char *id; size_t ctx, max_tok; bool vision, paid; } CuratedModel;
static const CuratedModel CURATED[] = {
    { "poolside/laguna-s-2.1:free", 262144, 32768, false, false }, { "recursive/flint-v1.0:free", 262144, 32768, false, false },
    { "nvidia/nemotron-3-ultra-550b-a55b:free", 1000000, 32768, false, false }, { "nvidia/nemotron-3.5-super-vl:free", 1000000, 32768, true, false },
    { "google/gemma-4-31b-it:free", 262144, 16384, true, false }, { "poolside/laguna-xs-2.1:free", 262144, 32768, false, false },
    { "google/gemma-4-26b-a4b-it:free", 262144, 16384, true, false }, { "deepseek/deepseek-v4-flash", 1048576, 65536, false, true },
    { "deepseek/deepseek-v4-pro", 1048576, 65536, false, true }, { "deepseek/deepseek-v4.1-flash", 1048576, 65536, true, true },
};
static const char *const EFFORTS[] = { "off", "minimal", "low", "medium", "high", "xhigh", "max" };
static const char *const BLOCKED_PROJ[] = {
    "providers", "peers", "mcpServers", "permissions", "rules", "agentsSkills",
    "updateCheck", "updateChannel", "mode", "sandbox", "toolNetwork", "harnessMode", "webTools"
};

static void set_str(char **dst, const char *val) { char *d = val ? bs_strdup(val) : NULL; free(*dst); *dst = d; }
static void path_join(char *dst, size_t cap, const char *a, const char *b) { size_t al = strlen(a), bl = strlen(b); if (al + 1 + bl >= cap) dst[0] = '\0'; else { memcpy(dst, a, al); dst[al] = '/'; memcpy(dst + al + 1, b, bl + 1); } }
static bool env_nonempty(const char *name, char *out, size_t cap) { const char *v = getenv(name); if (!v) return false; char *t = bs_strdup(v); if (!t) return false; trim_ascii(t); bool ok = (*t != '\0'); if (ok && out && cap) snprintf(out, cap, "%s", t); free(t); return ok; }
static void lower_trim(const char *in, char *out, size_t cap) { if (!out || !cap) return; snprintf(out, cap, "%s", in ? in : ""); trim_ascii(out); for (size_t i = 0; out[i]; i++) out[i] = (char)tolower((unsigned char)out[i]); }
static bool parse_bool_strict(const char *s, bool *out) { char b[32]; lower_trim(s, b, sizeof(b)); if (!strcmp(b, "1") || !strcmp(b, "true") || !strcmp(b, "yes") || !strcmp(b, "on")) { *out = true; return true; } if (!strcmp(b, "0") || !strcmp(b, "false") || !strcmp(b, "no") || !strcmp(b, "off")) { *out = false; return true; } return false; }
static bool parse_u64_strict(const char *s, uint64_t *out) { if (!s) return false; char b[64]; snprintf(b, sizeof(b), "%s", s); trim_ascii(b); if (!b[0] || b[0] == '-') return false; errno = 0; char *ep = NULL; unsigned long long v = strtoull(b, &ep, 10); if (errno || !ep || *ep) return false; *out = (uint64_t)v; return true; }
static bool ends_with(const char *s, const char *sfx) { size_t sl = strlen(s), xl = strlen(sfx); return sl >= xl && !memcmp(s + sl - xl, sfx, xl); }
static bool in3(const char *s, const char *a, const char *b, const char *c) { return !strcmp(s, a) || !strcmp(s, b) || (c && !strcmp(s, c)); }
static void kv_list_free(HttpHeader *kv, size_t n) { for (size_t i = 0; kv && i < n; i++) { free((void *)kv[i].name); free((void *)kv[i].value); } free(kv); }
static void subopts_free(SubagentOption *o, size_t n) { for (size_t i = 0; o && i < n; i++) { free(o[i].name); free(o[i].model); free(o[i].effort); free(o[i].note); } free(o); }

void bs_paths_get(BsPaths *out) {
    if (!out) return; else memset(out, 0, sizeof(*out));
    if (!env_nonempty("HOME", out->home, sizeof(out->home))) snprintf(out->home, sizeof(out->home), ".");
    if (!env_nonempty("BS_HOME", out->bs_home, sizeof(out->bs_home))) path_join(out->bs_home, sizeof(out->bs_home), out->home, ".bs");
    if (!env_nonempty("BS_HARNESS_HOME", out->harness_home, sizeof(out->harness_home))) path_join(out->harness_home, sizeof(out->harness_home), out->bs_home, "harness");
    static const struct { size_t off; const char *rel; } map[] = {
        { offsetof(BsPaths, config_file), "config.json" }, { offsetof(BsPaths, keys_file), "keys.json" },
        { offsetof(BsPaths, peer_tokens_file), "peer-tokens.json" }, { offsetof(BsPaths, peerd_cert), "peerd-cert.pem" },
        { offsetof(BsPaths, peerd_key), "peerd-key.pem" }, { offsetof(BsPaths, model_cache), "cache/openrouter-models.json" },
        { offsetof(BsPaths, update_cache), "cache/update-check.json" }, { offsetof(BsPaths, session_titles), "session-titles.json" },
        { offsetof(BsPaths, logs_dir), "logs" }, { offsetof(BsPaths, kv_cache), "kv-cache" }, { offsetof(BsPaths, kv_cache_splash), "kv-cache-splash" },
    };
    for (size_t i = 0; i < 11; i++) path_join((char *)out + map[i].off, PATH_MAX, out->bs_home, map[i].rel);
}
void bs_ensure_home(void) {
    BsPaths p; bs_paths_get(&p); char skills[PATH_MAX], cache[PATH_MAX];
    path_join(skills, sizeof(skills), p.bs_home, "skills"); path_join(cache, sizeof(cache), p.bs_home, "cache");
    const char *dirs[] = { p.bs_home, p.harness_home, p.logs_dir, skills, cache, p.kv_cache };
    for (size_t i = 0; i < 6; i++) { ensure_dir_p(dirs[i], 0700); chmod(dirs[i], 0700); }
}

ModeId parse_mode_id(const char *s, bool *ok) {
    char b[64]; lower_trim(s, b, sizeof(b)); ModeId m = MODE_ASK; bool hit = true;
    if (in3(b, "plan", "read-only", "readonly")) m = MODE_PLAN;
    else if (in3(b, "ask", "default", "normal")) m = MODE_ASK;
    else if (in3(b, "auto", "agent", "acceptedits") || !strcmp(b, "accept-edits")) m = MODE_AUTO;
    else if (in3(b, "dont-ask", "dontask", NULL)) m = MODE_DONT_ASK;
    else if (in3(b, "always-approve", "alwaysapprove", "yolo") || in3(b, "bypasspermissions", "bypass-permissions", "danger-full-access") || !strcmp(b, "full-access")) m = MODE_ALWAYS_APPROVE;
    else hit = false;
    if (ok) *ok = hit;
    return m;
}
const char *mode_id_name(ModeId m) { static const char *const n[] = { "ask", "plan", "auto", "dont-ask", "always-approve" }; return (m >= MODE_ASK && m <= MODE_ALWAYS_APPROVE) ? n[m] : "ask"; }
ModeId next_mode_id(ModeId m) { return m == MODE_ASK ? MODE_PLAN : m == MODE_PLAN ? MODE_AUTO : m == MODE_AUTO ? MODE_ALWAYS_APPROVE : m == MODE_ALWAYS_APPROVE ? MODE_ASK : MODE_PLAN; }
static const char *canonical_sandbox(const char *s) {
    char b[64]; lower_trim(s, b, sizeof(b));
    if (in3(b, "workspace", "workspace-write", NULL)) return "workspace";
    if (in3(b, "read-only", "readonly", NULL)) return "read-only";
    return !strcmp(b, "strict") ? "strict" : (in3(b, "off", "none", "danger-full-access") || !strcmp(b, "full-access")) ? "off" : NULL;
}
SandboxPreset resolve_sandbox_preset(const char *sandbox_str, ModeId mode, bool *strict_out) {
    const char *cs = canonical_sandbox(sandbox_str); if (strict_out) *strict_out = (cs && !strcmp(cs, "strict"));
    if (mode == MODE_PLAN) return SANDBOX_READ_ONLY; else if (mode == MODE_ALWAYS_APPROVE) return SANDBOX_DANGER_FULL_ACCESS;
    return (cs && !strcmp(cs, "off")) ? SANDBOX_DANGER_FULL_ACCESS : (cs && (!strcmp(cs, "read-only") || !strcmp(cs, "strict"))) ? SANDBOX_READ_ONLY : SANDBOX_WORKSPACE_WRITE;
}
const char *sandbox_preset_name(SandboxPreset p) { return p == SANDBOX_READ_ONLY ? "read-only" : p == SANDBOX_DANGER_FULL_ACCESS ? "danger-full-access" : "workspace-write"; }
bool resolve_effort(const char *s, char *out, size_t cap) {
    if (!s || !out || !cap) return false; else { char b[32]; lower_trim(s, b, sizeof(b)); if (!b[0] || !strcmp(b, "default")) { out[0] = '\0'; return true; } const char *r = !strcmp(b, "none") ? "off" : b; for (size_t i = 0; i < 7; i++) if (!strcmp(r, EFFORTS[i])) { snprintf(out, cap, "%s", r); return true; } return false; }
}

static int write_json_file(const char *path, const Json *v, mode_t mode) {
    Buf out; buf_init(&out); json_write(&out, v); buf_push_c(&out, '\n');
    int rc = write_atomic(path, out.data, out.len, mode); buf_free(&out); return rc;
}
static bool json_equal(const Json *a, const Json *b) {
    if (a == b) return true; else if (!a || !b || a->kind != b->kind) return false;
    if (a->kind == J_NULL) return true; else if (a->kind == J_BOOL) return a->u.b == b->u.b; else if (a->kind == J_NUM) return a->u.num == b->u.num;
    if (a->kind == J_STR) return a->u.str.len == b->u.str.len && !memcmp(a->u.str.s, b->u.str.s, a->u.str.len);
    if (a->kind == J_ARR) { if (a->u.arr.len != b->u.arr.len) return false; for (size_t i = 0; i < a->u.arr.len; i++) if (!json_equal(a->u.arr.items[i], b->u.arr.items[i])) return false; return true; }
    if (a->u.obj.len != b->u.obj.len) return false;
    for (size_t i = 0; i < a->u.obj.len; i++) if (!json_equal(a->u.obj.items[i].val, json_get(b, a->u.obj.items[i].key))) return false;
    return true;
}
static void json_parse_str_list(const Json *arr, char ***out, size_t *out_n) {
    if (!arr || arr->kind != J_ARR) return; else { str_list_free(*out, *out_n); *out = NULL; *out_n = 0; }
    if (arr->u.arr.len) { *out = (char **)calloc(arr->u.arr.len, sizeof(char *)); for (size_t i = 0; i < arr->u.arr.len; i++) if (arr->u.arr.items[i]->kind == J_STR) (*out)[(*out_n)++] = bs_strdup(arr->u.arr.items[i]->u.str.s); }
}
static Json *str_list_to_json(Arena *a, char *const *items, size_t n) { Json *arr = json_new_arr(a); for (size_t i = 0; i < n; i++) json_arr_push(a, arr, json_new_str(a, items[i])); return arr; }
static void json_parse_kv(const Json *obj, HttpHeader **out, size_t *out_n) {
    if (!obj || obj->kind != J_OBJ) return; else { kv_list_free(*out, *out_n); *out = NULL; *out_n = 0; }
    if (!obj->u.obj.len) return; else *out = (HttpHeader *)calloc(obj->u.obj.len, sizeof(HttpHeader));
    for (size_t i = 0; i < obj->u.obj.len; i++) if (obj->u.obj.items[i].val->kind == J_STR) { (*out)[*out_n].name = bs_strdup(obj->u.obj.items[i].key); (*out)[(*out_n)++].value = bs_strdup(obj->u.obj.items[i].val->u.str.s); }
}
static Json *kv_to_json(Arena *a, const HttpHeader *kv, size_t n, bool mask) {
    Json *o = json_new_obj(a); for (size_t i = 0; i < n; i++) json_obj_set(a, o, kv[i].name, json_new_str(a, mask ? "\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2\xE2\x80\xA2" : kv[i].value)); return o;
}

typedef enum { FK_STR = 0, FK_OPT_STR, FK_BOOL, FK_TRIBOOL, FK_SIZE, FK_U64, FK_SPECIAL } FieldKind;
typedef struct { const char *cli_key, *json_key, *aliases; FieldKind kind; size_t off; const char *def_s; uint64_t def_n; bool proj_blk; } CfgField;
static const CfgField CFG_FIELDS[] = {
    { "provider", "provider", "", FK_STR, offsetof(BsConfig, provider), "openrouter", 0, false },
    { "default_model", "model", "model", FK_STR, offsetof(BsConfig, model), BS_DEFAULT_MODEL, 0, false },
    { "permission_mode", "mode", "mode,default_permission_mode", FK_STR, offsetof(BsConfig, mode), "ask", 0, true },
    { "reasoning_effort", "effort", "effort,model_reasoning_effort", FK_STR, offsetof(BsConfig, effort), "", 0, false },
    { "vision_model", "visionModel", "visionModel", FK_OPT_STR, offsetof(BsConfig, vision_model), NULL, 0, false },
    { "model_variant", "modelVariant", "modelVariant,variant", FK_STR, offsetof(BsConfig, model_variant), "", 0, false },
    { "agents_skills", "agentsSkills", "agentsSkills", FK_BOOL, offsetof(BsConfig, agents_skills), NULL, 0, true },
    { "max_steps", "maxSteps", "maxSteps,max_turns", FK_SIZE, offsetof(BsConfig, max_steps), NULL, 0, false },
    { "max_repeat_tool_calls", "maxRepeatToolCalls", "maxRepeatToolCalls", FK_SIZE, offsetof(BsConfig, max_repeat_tool_calls), NULL, 0, false },
    { "max_subagents", "maxSubagents", "maxSubagents", FK_SIZE, offsetof(BsConfig, max_subagents), NULL, 40, false },
    { "max_agents", "maxAgents", "maxAgents,max_concurrent_agents", FK_SIZE, offsetof(BsConfig, max_agents), NULL, 0, false },
    { "kv_cache_ttl", "kvCacheTtl", "kvCacheTtl", FK_U64, offsetof(BsConfig, kv_cache_ttl), NULL, 24, false },
    { "compact_threshold", "compactThreshold", "compactThreshold", FK_SIZE, offsetof(BsConfig, compact_threshold), NULL, 0, false },
    { "auto_continue", "autoContinue", "autoContinue,max_auto_continue", FK_SIZE, offsetof(BsConfig, auto_continue), NULL, 5, false },
    { "auto_update", "updateCheck", "updateCheck,check_for_updates,update_check", FK_BOOL, offsetof(BsConfig, update_check), NULL, 1, true },
    { "update_channel", "updateChannel", "updateChannel", FK_STR, offsetof(BsConfig, update_channel), "stable", 0, true },
    { "harness_mode", "harnessMode", "harnessMode", FK_STR, offsetof(BsConfig, harness_mode), "ptc", 0, true },
    { "team", "team", "agentTeam,agent_team", FK_BOOL, offsetof(BsConfig, team), NULL, 1, false },
    { "web_search", "webTools", "webTools,web_tools", FK_TRIBOOL, offsetof(BsConfig, web_tools), NULL, (uint64_t)-1, true },
    { "web_model", "webModel", "webModel", FK_STR, offsetof(BsConfig, web_model), "", 0, false },
    { "sandbox", "sandbox", "", FK_STR, offsetof(BsConfig, sandbox), "", 0, true },
    { "sandbox_mode", NULL, "", FK_SPECIAL, 0, NULL, 0, true },
    { "tool_network", "toolNetwork", "toolNetwork,network_access", FK_BOOL, offsetof(BsConfig, tool_network), NULL, 0, true },
    { "rules", "rules", "append_system_prompt,instructions", FK_STR, offsetof(BsConfig, rules), "", 0, true },
    { "show_thinking_blocks", "showThinking", "showThinking,show_thinking,thinking", FK_BOOL, offsetof(BsConfig, show_thinking), NULL, 1, false },
    { "remember_tool_approvals", "rememberToolApprovals", "rememberToolApprovals", FK_BOOL, offsetof(BsConfig, remember_tool_approvals), NULL, 1, false },
    { "plan_mode", "planMode", "planMode", FK_BOOL, offsetof(BsConfig, plan_mode), NULL, 1, false },
    { "show_tips", "showTips", "showTips", FK_BOOL, offsetof(BsConfig, show_tips), NULL, 0, false },
    { "default_selected_permission", "defaultSelectedPermission", "defaultSelectedPermission", FK_STR, offsetof(BsConfig, default_selected_permission), "allow", 0, false },
    { "approval_key_window_ms", "approvalKeyWindowMs", "approvalKeyWindowMs", FK_U64, offsetof(BsConfig, approval_key_window_ms), NULL, 250, false },
    { "fallback_models", "fallbackModels", "fallbackModels,fallback", FK_SPECIAL, 0, NULL, 0, false },
    { "openrouter_models", "openrouterModels", "openrouterModels", FK_SPECIAL, 0, NULL, 0, false },
    { "subagent_model", "subagentModel", "subagentModel,subagents", FK_SPECIAL, 0, NULL, 0, false },
    { "subagent_model_options", NULL, "subagentModelOptions", FK_SPECIAL, 0, NULL, 0, false },
    { "subagent_effort", "subagentEffort", "subagentEffort", FK_SPECIAL, 0, NULL, 0, false },
    { "subagent_effort_options", NULL, "subagentEffortOptions", FK_SPECIAL, 0, NULL, 0, false },
};
#define N_CFG_FIELDS (sizeof(CFG_FIELDS) / sizeof(CFG_FIELDS[0]))

static void field_reset(BsConfig *cfg, const CfgField *f) {
    char *b = (char *)cfg;
    if (f->kind <= FK_OPT_STR) set_str((char **)(b + f->off), f->def_s);
    else if (f->kind == FK_BOOL) *(bool *)(b + f->off) = (f->def_n != 0);
    else if (f->kind == FK_TRIBOOL) *(int *)(b + f->off) = (int)(int64_t)f->def_n;
    else if (f->kind == FK_SIZE) *(size_t *)(b + f->off) = (size_t)f->def_n;
    else if (f->kind == FK_U64) *(uint64_t *)(b + f->off) = f->def_n;
}
void config_init_defaults(BsConfig *cfg) {
    if (!cfg) return; else memset(cfg, 0, sizeof(*cfg));
    for (size_t i = 0; i < N_CFG_FIELDS; i++) field_reset(cfg, &CFG_FIELDS[i]);
    cfg->subagent_model_mode = bs_strdup("inherit"); cfg->subagent_effort_mode = bs_strdup("inherit");
}
void config_free(BsConfig *cfg) {
    if (!cfg) return; else for (size_t i = 0; i < N_CFG_FIELDS; i++) if (CFG_FIELDS[i].kind <= FK_OPT_STR) free(*(char **)((char *)cfg + CFG_FIELDS[i].off));
    str_list_free(cfg->fallback_models, cfg->n_fallback_models); free(cfg->subagent_model_mode); free(cfg->subagent_model); subopts_free(cfg->subagent_model_opts, cfg->n_subagent_model_opts);
    free(cfg->subagent_effort_mode); free(cfg->subagent_effort); subopts_free(cfg->subagent_effort_opts, cfg->n_subagent_effort_opts);
    for (size_t i = 0; i < cfg->n_providers; i++) { ProviderConfig *p = &cfg->providers[i]; free(p->name); free(p->base_url); str_list_free(p->models, p->n_models); free(p->preset); free(p->key_env); free(p->api); free(p->tunnel_host); free(p->tunnel_remote_host); kv_list_free(p->headers, p->n_headers); free(p->raw_json); }
    for (size_t i = 0; i < cfg->n_peers; i++) { PeerConfig *r = &cfg->peers[i]; free(r->name); free(r->ssh); free(r->fallback_ssh); free(r->remote_home); free(r->peerd_url); free(r->peerd_fingerprint); }
    for (size_t i = 0; i < cfg->n_mcp_servers; i++) { McpServerConfig *m = &cfg->mcp_servers[i]; free(m->name); free(m->kind); free(m->command); str_list_free(m->args, m->n_args); kv_list_free(m->env, m->n_env); free(m->url); kv_list_free(m->headers, m->n_headers); }
    free(cfg->providers); free(cfg->peers); free(cfg->mcp_servers); str_list_free(cfg->openrouter_models, cfg->n_openrouter_models);
    str_list_free(cfg->allow_rules, cfg->n_allow_rules); str_list_free(cfg->deny_rules, cfg->n_deny_rules);
    free(cfg->project_file); free(cfg->raw_user_json); memset(cfg, 0, sizeof(*cfg));
}
const ProviderConfig *config_find_provider(const BsConfig *cfg, const char *name) { for (size_t i = 0; cfg && name && i < cfg->n_providers; i++) if (cfg->providers[i].name && !strcmp(cfg->providers[i].name, name)) return &cfg->providers[i]; return NULL; }
const PeerConfig *config_find_peer(const BsConfig *cfg, const char *name) { for (size_t i = 0; cfg && name && i < cfg->n_peers; i++) if (cfg->peers[i].name && !strcmp(cfg->peers[i].name, name)) return &cfg->peers[i]; return NULL; }

typedef struct { const char *k; size_t off; } StrOff;
static const StrOff PEER_STRS[] = { { "ssh", offsetof(PeerConfig, ssh) }, { "fallbackSsh", offsetof(PeerConfig, fallback_ssh) }, { "remoteHome", offsetof(PeerConfig, remote_home) }, { "peerdUrl", offsetof(PeerConfig, peerd_url) }, { "peerdFingerprint", offsetof(PeerConfig, peerd_fingerprint) } };
static const StrOff MCP_STRS[]  = { { "type", offsetof(McpServerConfig, kind) }, { "command", offsetof(McpServerConfig, command) }, { "url", offsetof(McpServerConfig, url) } };
static const StrOff PROV_STRS[] = { { "preset", offsetof(ProviderConfig, preset) }, { "keyEnv", offsetof(ProviderConfig, key_env) }, { "api", offsetof(ProviderConfig, api) } };

static void apply_stroffs(const Json *o, void *st, const StrOff *m, size_t n) { for (size_t i = 0; i < n; i++) { const char *s = json_str(o, m[i].k, NULL); if (s) set_str((char **)((char *)st + m[i].off), s); } }
static void ser_stroffs(Arena *a, Json *o, const void *st, const StrOff *m, size_t n) { for (size_t i = 0; i < n; i++) { const char *s = *(const char *const *)((const char *)st + m[i].off); if (s) json_obj_set(a, o, m[i].k, json_new_str(a, s)); } }
static void parse_subopts(const Json *arr, bool eff, SubagentOption **out, size_t *out_n) {
    if (!arr || arr->kind != J_ARR) return; else { subopts_free(*out, *out_n); *out = NULL; *out_n = 0; if (!arr->u.arr.len) return; }
    *out = (SubagentOption *)calloc(arr->u.arr.len, sizeof(SubagentOption));
    for (size_t i = 0; i < arr->u.arr.len; i++) { const Json *it = arr->u.arr.items[i]; if (it->kind == J_OBJ) { SubagentOption *o = &(*out)[(*out_n)++]; o->name = bs_strdup(json_str(it, "name", "")); if (eff) o->effort = bs_strdup(json_str(it, "effort", "")); else o->model = bs_strdup(json_str(it, "model", "")); o->note = bs_strdup(json_str(it, "note", "")); } }
}
static Json *ser_subopts(Arena *a, const SubagentOption *o, size_t n, bool eff) {
    Json *arr = json_new_arr(a);
    for (size_t i = 0; i < n; i++) { Json *it = json_new_obj(a); json_obj_set(a, it, "name", json_new_str(a, o[i].name ? o[i].name : "")); json_obj_set(a, it, eff ? "effort" : "model", json_new_str(a, eff ? (o[i].effort ? o[i].effort : "") : (o[i].model ? o[i].model : ""))); json_obj_set(a, it, "note", json_new_str(a, o[i].note ? o[i].note : "")); json_arr_push(a, arr, it); }
    return arr;
}
static void parse_subagent_obj(const Json *o, bool eff, char **mode, char **val, SubagentOption **opts, size_t *n) { if (o && o->kind == J_OBJ) { const char *m = json_str(o, "mode", NULL), *vk = eff ? "effort" : "model"; if (m) set_str(mode, m); if (json_get(o, vk)) set_str(val, json_str(o, vk, NULL)); parse_subopts(json_get(o, "options"), eff, opts, n); } }
static Json *ser_subagent_obj(Arena *a, bool eff, const char *mode, const char *val, const SubagentOption *opts, size_t n) { Json *o = json_new_obj(a); json_obj_set(a, o, "mode", json_new_str(a, mode ? mode : "inherit")); if (val) json_obj_set(a, o, eff ? "effort" : "model", json_new_str(a, val)); if (n) json_obj_set(a, o, "options", ser_subopts(a, opts, n, eff)); return o; }
static void config_apply_json(BsConfig *cfg, const Json *root, bool is_proj) {
    if (!cfg || !root || root->kind != J_OBJ) return; else {
        char *base = (char *)cfg;
        for (size_t i = 0; i < N_CFG_FIELDS; i++) {
            const CfgField *f = &CFG_FIELDS[i]; const Json *v = f->json_key ? json_get(root, f->json_key) : NULL;
            if (!v || (is_proj && f->proj_blk)) continue;
            if (f->kind == FK_STR && v->kind == J_STR) set_str((char **)(base + f->off), v->u.str.s);
            else if (f->kind == FK_OPT_STR) set_str((char **)(base + f->off), v->kind == J_STR ? v->u.str.s : NULL);
            else if (f->kind == FK_BOOL && v->kind == J_BOOL) *(bool *)(base + f->off) = v->u.b;
            else if (f->kind == FK_TRIBOOL) *(int *)(base + f->off) = (v->kind == J_BOOL) ? (v->u.b ? 1 : 0) : -1;
            else if (f->kind == FK_SIZE && v->kind == J_NULL && !strcmp(f->json_key, "autoContinue")) *(size_t *)(base + f->off) = 0;
            else if (f->kind == FK_SIZE && v->kind == J_NUM && v->u.num >= 0) *(size_t *)(base + f->off) = (size_t)v->u.num;
            else if (f->kind == FK_U64 && v->kind == J_NUM && v->u.num >= 0) *(uint64_t *)(base + f->off) = (uint64_t)v->u.num;
        }
    }
    const Json *fb = json_get(root, "fallbackModels");
    if (fb && fb->kind == J_NULL) { str_list_free(cfg->fallback_models, cfg->n_fallback_models); cfg->fallback_models = NULL; cfg->n_fallback_models = 0; cfg->has_explicit_fallback = false; }
    else if (fb && fb->kind == J_ARR) { cfg->has_explicit_fallback = true; json_parse_str_list(fb, &cfg->fallback_models, &cfg->n_fallback_models); }
    json_parse_str_list(json_get(root, "openrouterModels"), &cfg->openrouter_models, &cfg->n_openrouter_models);
    parse_subagent_obj(json_get(root, "subagentModel"), false, &cfg->subagent_model_mode, &cfg->subagent_model, &cfg->subagent_model_opts, &cfg->n_subagent_model_opts);
    parse_subagent_obj(json_get(root, "subagentEffort"), true, &cfg->subagent_effort_mode, &cfg->subagent_effort, &cfg->subagent_effort_opts, &cfg->n_subagent_effort_opts);
    if (is_proj) return;
    const Json *provs = json_get(root, "providers"), *peers = json_get(root, "peers"), *mcps = json_get(root, "mcpServers"), *perms = json_get(root, "permissions");
    if (provs && provs->kind == J_OBJ && provs->u.obj.len) {
        cfg->providers = (ProviderConfig *)calloc(provs->u.obj.len, sizeof(ProviderConfig));
        for (size_t i = 0; i < provs->u.obj.len; i++) {
            const Json *pv = provs->u.obj.items[i].val; if (pv->kind != J_OBJ) continue;
            ProviderConfig *pc = &cfg->providers[cfg->n_providers++]; pc->name = bs_strdup(provs->u.obj.items[i].key);
            pc->base_url = bs_strdup(json_str(pv, "baseURL", json_str(pv, "baseUrl", ""))); json_parse_str_list(json_get(pv, "models"), &pc->models, &pc->n_models);
            apply_stroffs(pv, pc, PROV_STRS, 3); pc->no_key = json_bool(pv, "noKey", false); json_parse_kv(json_get(pv, "headers"), &pc->headers, &pc->n_headers);
            const Json *st = json_get(pv, "sshTunnel");
            if (st && st->kind == J_OBJ) { pc->has_tunnel = true; pc->tunnel_host = bs_strdup(json_str(st, "host", "")); if (json_str(st, "remoteHost", NULL)) pc->tunnel_remote_host = bs_strdup(json_str(st, "remoteHost", "")); pc->tunnel_remote_port = (uint16_t)json_i64(st, "remotePort", 0); pc->tunnel_local_port = (uint16_t)json_i64(st, "localPort", 0); }
            Buf rb; buf_init(&rb); json_write(&rb, pv); pc->raw_json = buf_take(&rb, NULL);
        }
    }
    if (peers && peers->kind == J_OBJ && peers->u.obj.len) { cfg->peers = (PeerConfig *)calloc(peers->u.obj.len, sizeof(PeerConfig)); for (size_t i = 0; i < peers->u.obj.len; i++) { const Json *pv = peers->u.obj.items[i].val; if (pv->kind == J_OBJ) { PeerConfig *pr = &cfg->peers[cfg->n_peers++]; pr->name = bs_strdup(peers->u.obj.items[i].key); apply_stroffs(pv, pr, PEER_STRS, 5); pr->auto_sync = json_bool(pv, "autoSync", false); pr->last_sync_at = (uint64_t)json_i64(pv, "lastSyncAt", 0); } } }
    if (mcps && mcps->kind == J_OBJ && mcps->u.obj.len) { cfg->mcp_servers = (McpServerConfig *)calloc(mcps->u.obj.len, sizeof(McpServerConfig)); for (size_t i = 0; i < mcps->u.obj.len; i++) { const Json *mv = mcps->u.obj.items[i].val; if (mv->kind == J_OBJ) { McpServerConfig *mc = &cfg->mcp_servers[cfg->n_mcp_servers++]; mc->name = bs_strdup(mcps->u.obj.items[i].key); apply_stroffs(mv, mc, MCP_STRS, 3); json_parse_str_list(json_get(mv, "args"), &mc->args, &mc->n_args); json_parse_kv(json_get(mv, "env"), &mc->env, &mc->n_env); json_parse_kv(json_get(mv, "headers"), &mc->headers, &mc->n_headers); mc->enabled = json_bool(mv, "enabled", true); } } }
    if (perms && perms->kind == J_OBJ) { json_parse_str_list(json_get(perms, "allow"), &cfg->allow_rules, &cfg->n_allow_rules); json_parse_str_list(json_get(perms, "deny"), &cfg->deny_rules, &cfg->n_deny_rules); }
}
static Json *config_to_json(Arena *a, const BsConfig *cfg, bool mask) {
    Json *root = json_new_obj(a), *provs = json_new_obj(a), *mcps = json_new_obj(a), *perms = json_new_obj(a); const char *base = (const char *)cfg;
    for (size_t i = 0; i < N_CFG_FIELDS; i++) {
        const CfgField *f = &CFG_FIELDS[i]; if (!f->json_key) continue;
        if (f->kind == FK_STR) json_obj_set(a, root, f->json_key, json_new_str(a, *(const char *const *)(base + f->off) ? *(const char *const *)(base + f->off) : ""));
        else if (f->kind == FK_OPT_STR && *(const char *const *)(base + f->off)) json_obj_set(a, root, f->json_key, json_new_str(a, *(const char *const *)(base + f->off)));
        else if (f->kind == FK_BOOL) json_obj_set(a, root, f->json_key, json_new_bool(a, *(const bool *)(base + f->off)));
        else if (f->kind == FK_TRIBOOL && *(const int *)(base + f->off) >= 0) json_obj_set(a, root, f->json_key, json_new_bool(a, *(const int *)(base + f->off) != 0));
        else if (f->kind == FK_SIZE) json_obj_set(a, root, f->json_key, json_new_num(a, (double)*(const size_t *)(base + f->off)));
        else if (f->kind == FK_U64) json_obj_set(a, root, f->json_key, json_new_num(a, (double)*(const uint64_t *)(base + f->off)));
    }
    if (cfg->has_explicit_fallback) json_obj_set(a, root, "fallbackModels", str_list_to_json(a, cfg->fallback_models, cfg->n_fallback_models));
    json_obj_set(a, root, "subagentModel", ser_subagent_obj(a, false, cfg->subagent_model_mode, cfg->subagent_model, cfg->subagent_model_opts, cfg->n_subagent_model_opts));
    json_obj_set(a, root, "subagentEffort", ser_subagent_obj(a, true, cfg->subagent_effort_mode, cfg->subagent_effort, cfg->subagent_effort_opts, cfg->n_subagent_effort_opts));
    for (size_t i = 0; i < cfg->n_providers; i++) {
        const ProviderConfig *pc = &cfg->providers[i]; Json *po = pc->raw_json ? json_parse(a, pc->raw_json, strlen(pc->raw_json), NULL, 0) : NULL;
        if (!po || po->kind != J_OBJ) po = json_new_obj(a);
        json_obj_set(a, po, "baseURL", json_new_str(a, pc->base_url ? pc->base_url : "")); json_obj_set(a, po, "models", str_list_to_json(a, pc->models, pc->n_models)); ser_stroffs(a, po, pc, PROV_STRS, 3);
        if (pc->no_key) json_obj_set(a, po, "noKey", json_new_bool(a, true));
        if (pc->n_headers) json_obj_set(a, po, "headers", kv_to_json(a, pc->headers, pc->n_headers, mask));
        if (pc->has_tunnel) { Json *st = json_new_obj(a); json_obj_set(a, st, "host", json_new_str(a, pc->tunnel_host ? pc->tunnel_host : "")); if (pc->tunnel_remote_host) json_obj_set(a, st, "remoteHost", json_new_str(a, pc->tunnel_remote_host)); json_obj_set(a, st, "remotePort", json_new_num(a, pc->tunnel_remote_port)); if (pc->tunnel_local_port) json_obj_set(a, st, "localPort", json_new_num(a, pc->tunnel_local_port)); json_obj_set(a, po, "sshTunnel", st); }
        json_obj_set(a, provs, pc->name, po);
    }
    json_obj_set(a, root, "providers", provs);
    if (cfg->n_peers) { Json *peers = json_new_obj(a); for (size_t i = 0; i < cfg->n_peers; i++) { const PeerConfig *pr = &cfg->peers[i]; Json *po = json_new_obj(a); ser_stroffs(a, po, pr, PEER_STRS, 5); if (pr->auto_sync) json_obj_set(a, po, "autoSync", json_new_bool(a, true)); if (pr->last_sync_at) json_obj_set(a, po, "lastSyncAt", json_new_num(a, (double)pr->last_sync_at)); json_obj_set(a, peers, pr->name, po); } json_obj_set(a, root, "peers", peers); }
    json_obj_set(a, root, "openrouterModels", str_list_to_json(a, cfg->openrouter_models, cfg->n_openrouter_models));
    for (size_t i = 0; i < cfg->n_mcp_servers; i++) { const McpServerConfig *mc = &cfg->mcp_servers[i]; Json *mo = json_new_obj(a); ser_stroffs(a, mo, mc, MCP_STRS, 3); if (mc->n_args) json_obj_set(a, mo, "args", str_list_to_json(a, mc->args, mc->n_args)); if (mc->n_env) json_obj_set(a, mo, "env", kv_to_json(a, mc->env, mc->n_env, false)); if (mc->n_headers) json_obj_set(a, mo, "headers", kv_to_json(a, mc->headers, mc->n_headers, false)); json_obj_set(a, mo, "enabled", json_new_bool(a, mc->enabled)); json_obj_set(a, mcps, mc->name, mo); }
    json_obj_set(a, root, "mcpServers", mcps); json_obj_set(a, perms, "allow", str_list_to_json(a, cfg->allow_rules, cfg->n_allow_rules)); json_obj_set(a, perms, "deny", str_list_to_json(a, cfg->deny_rules, cfg->n_deny_rules)); json_obj_set(a, root, "permissions", perms);
    return root;
}

static Json *parse_json_file(Arena *a, const char *path) { Buf b; buf_init(&b); Json *j = NULL; if (read_file_buf(path, BS_CFG_MAX_BYTES, &b) == 0 && b.len) j = json_parse(a, b.data, b.len, NULL, 0); buf_free(&b); return (j && j->kind == J_OBJ) ? j : json_new_obj(a); }
static bool find_project_config(const char *cwd, const char *home, char *out, size_t cap) {
    char cur[PATH_MAX], hreal[PATH_MAX], cand[PATH_MAX];
    if (cwd && cwd[0]) { if (!realpath(cwd, cur)) normalize_lexical_path(cwd, cur, sizeof(cur)); } else if (!getcwd(cur, sizeof(cur))) return false;
    if (home && home[0]) { if (!realpath(home, hreal)) normalize_lexical_path(home, hreal, sizeof(hreal)); } else hreal[0] = '\0';
    for (struct stat st; !(hreal[0] && !strcmp(cur, hreal)); ) {
        path_join(cand, sizeof(cand), strcmp(cur, "/") ? cur : "", ".bs/config.json");
        if (cand[0] && stat(cand, &st) == 0 && S_ISREG(st.st_mode)) { snprintf(out, cap, "%s", cand); return true; }
        char *sl = strrchr(cur, '/'); if (!sl || (sl == cur && !cur[1])) break;
        if (sl == cur) cur[1] = '\0'; else *sl = '\0';
    }
    return false;
}
void config_apply_env(BsConfig *cfg) {
    if (!cfg) return;
    static const struct { const char *env, *key; } map[] = {
        { "BS_PROVIDER", "provider" }, { "BS_VISION_MODEL", "vision_model" }, { "BS_MODEL_VARIANT", "model_variant" }, { "BS_EFFORT", "reasoning_effort" },
        { "BS_PERMISSION_MODE", "permission_mode" }, { "BS_SANDBOX", "sandbox" }, { "BS_TOOL_NETWORK", "tool_network" }, { "BS_MAX_AGENTS", "max_agents" },
        { "BS_KV_CACHE_TTL", "kv_cache_ttl" }, { "BS_COMPACT_THRESHOLD", "compact_threshold" }, { "BS_AGENTS_SKILLS", "agents_skills" }, { "BSCODE_UPDATE_CHANNEL", "update_channel" },
    };
    char buf[512]; bool b;
    for (size_t i = 0; i < 12; i++) if (env_nonempty(map[i].env, buf, sizeof(buf))) setting_apply(cfg, map[i].key, buf, false, NULL);
    if (env_nonempty("BS_MODEL", buf, sizeof(buf))) setting_apply(cfg, "default_model", buf, false, NULL);
    if (env_nonempty("BSCODE_NO_UPDATE_CHECK", buf, sizeof(buf)) && parse_bool_strict(buf, &b) && b) cfg->update_check = false;
}
static void load_user_file(BsConfig *cfg, const char *path) { Buf raw; buf_init(&raw); if (read_file_buf(path, BS_CFG_MAX_BYTES, &raw) == 0 && raw.len) { Arena a; arena_init(&a, 8192); Json *j = json_parse(&a, raw.data, raw.len, NULL, 0); if (j && j->kind == J_OBJ) { cfg->raw_user_json = bs_strdup(raw.data); config_apply_json(cfg, j, false); } arena_free(&a); } buf_free(&raw); }
int config_load(BsConfig *cfg, const char *cwd, bool include_project) {
    if (!cfg) return -1; else config_init_defaults(cfg);
    BsPaths p; bs_paths_get(&p); load_user_file(cfg, p.config_file); char ppath[PATH_MAX];
    if (include_project && find_project_config(cwd, p.home, ppath, sizeof(ppath))) { Arena a; arena_init(&a, 4096); config_apply_json(cfg, parse_json_file(&a, ppath), true); arena_free(&a); cfg->project_file = bs_strdup(ppath); }
    config_apply_env(cfg); return 0;
}
int config_save_user(const BsConfig *cfg) {
    if (!cfg) return -1; else bs_ensure_home();
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 8192); BsConfig def; config_init_defaults(&def);
    Json *full = config_to_json(&a, cfg, false), *def_j = config_to_json(&a, &def, false); config_free(&def);
    Json *ex = cfg->raw_user_json ? json_parse(&a, cfg->raw_user_json, strlen(cfg->raw_user_json), NULL, 0) : parse_json_file(&a, p.config_file);
    if (!ex || ex->kind != J_OBJ) ex = json_new_obj(&a);
    Json *out = json_new_obj(&a);
    for (size_t i = 0; i < full->u.obj.len; i++) { const char *k = full->u.obj.items[i].key; Json *v = full->u.obj.items[i].val; const Json *dv = json_get(def_j, k); if (!dv || !json_equal(v, dv) || json_get(ex, k)) json_obj_set(&a, out, k, v); }
    for (size_t i = 0; i < ex->u.obj.len; i++) { const char *k = ex->u.obj.items[i].key; if (!json_get(out, k) && !json_get(def_j, k) && strcmp(k, "fallbackModels") && strcmp(k, "visionModel") && strcmp(k, "webTools") && strcmp(k, "peers")) json_obj_set(&a, out, k, ex->u.obj.items[i].val); }
    int rc = write_json_file(p.config_file, out, 0600); arena_free(&a); return rc;
}
int config_save_project(const BsConfig *cfg, const char *cwd) {
    if (!cfg) return -1;
    char target[PATH_MAX], cbuf[PATH_MAX];
    if (cfg->project_file && cfg->project_file[0]) snprintf(target, sizeof(target), "%s", cfg->project_file);
    else { if (!cwd || !cwd[0]) { if (!getcwd(cbuf, sizeof(cbuf))) return -1; cwd = cbuf; } path_join(target, sizeof(target), strcmp(cwd, "/") ? cwd : "", ".bs/config.json"); if (!target[0]) return -1; }
    BsPaths p; bs_paths_get(&p); BsConfig ucfg; config_init_defaults(&ucfg); load_user_file(&ucfg, p.config_file);
    Arena a; arena_init(&a, 8192); Json *cj = config_to_json(&a, cfg, false), *uj = config_to_json(&a, &ucfg, false), *proj = parse_json_file(&a, target); config_free(&ucfg);
    for (size_t i = 0; i < cj->u.obj.len; i++) { const char *k = cj->u.obj.items[i].key; bool blk = false; for (size_t b = 0; b < sizeof(BLOCKED_PROJ) / sizeof(BLOCKED_PROJ[0]); b++) if (!strcmp(k, BLOCKED_PROJ[b])) blk = true; if (!blk) { const Json *uv = json_get(uj, k); if (!uv || !json_equal(cj->u.obj.items[i].val, uv) || json_get(proj, k)) json_obj_set(&a, proj, k, cj->u.obj.items[i].val); } }
    if (!cfg->vision_model && !json_get(uj, "visionModel")) json_obj_del(proj, "visionModel");
    if (!cfg->has_explicit_fallback && !json_get(uj, "fallbackModels")) json_obj_del(proj, "fallbackModels");
    if (cfg->web_tools < 0 && !json_get(uj, "webTools")) json_obj_del(proj, "webTools");
    int rc = write_json_file(target, proj, 0600); arena_free(&a); return rc;
}

static const CfgField *find_setting(const char *key) {
    if (!key) return NULL;
    char k[128], norm[128]; snprintf(k, sizeof(k), "%s", key); trim_ascii(k); size_t kl = strlen(k);
    for (size_t i = 0; i <= kl && i < sizeof(norm); i++) norm[i] = (k[i] == '-') ? '_' : (char)tolower((unsigned char)k[i]);
    norm[sizeof(norm) - 1] = '\0';
    for (size_t i = 0; i < N_CFG_FIELDS; i++) { const CfgField *f = &CFG_FIELDS[i]; if (!strcmp(f->cli_key, k) || !strcmp(f->cli_key, norm)) return f; for (const char *al = f->aliases; *al; ) { const char *c = strchr(al, ','); size_t len = c ? (size_t)(c - al) : strlen(al); if ((kl == len && !memcmp(al, k, len)) || (strlen(norm) == len && !strncasecmp(al, norm, len))) return f; if (!c) break; else al = c + 1; } }
    return NULL;
}
int config_unset_project_key(const char *cwd, const char *cli_key) {
    if (!cli_key || !*cli_key) return -1;
    const CfgField *f = find_setting(cli_key);
    if (!f) return -1;
    const char *jk = f->json_key ? f->json_key : (!strcmp(f->cli_key, "sandbox_mode") ? "sandbox" : NULL);
    if (!jk) return -1;
    BsPaths p; bs_paths_get(&p);
    char target[PATH_MAX];
    if (!find_project_config(cwd, p.home, target, sizeof(target))) return 0;
    Buf raw; buf_init(&raw);
    if (read_file_buf(target, BS_CFG_MAX_BYTES, &raw) != 0) { buf_free(&raw); return -1; }
    if (!raw.len) { buf_free(&raw); return 0; }
    Arena a; arena_init(&a, 4096);
    Json *proj = json_parse(&a, raw.data, raw.len, NULL, 0);
    buf_free(&raw);
    if (!proj || proj->kind != J_OBJ) { arena_free(&a); return -1; }
    if (!json_get(proj, jk)) { arena_free(&a); return 0; }
    json_obj_del(proj, jk);
    int rc = write_json_file(target, proj, 0600);
    arena_free(&a);
    return rc;
}
static void parse_csv(const char *val, char ***out, size_t *out_n) {
    str_list_free(*out, *out_n); *out = NULL; *out_n = 0;
    for (const char *p = val; *p; ) { const char *c = strchr(p, ','); size_t len = c ? (size_t)(c - p) : strlen(p); char *it = (char *)malloc(len + 1); memcpy(it, p, len); it[len] = '\0'; trim_ascii(it); if (*it) { *out = (char **)realloc(*out, (*out_n + 1) * sizeof(char *)); (*out)[(*out_n)++] = it; } else free(it); if (!c) break; else p = c + 1; }
}
static int fail_msg(Buf *err, const char *fmt, const char *arg) { if (err) buf_printf(err, fmt, arg); return -1; }

int setting_apply(BsConfig *cfg, const char *key, const char *val, bool is_project, Buf *err) {
    if (!cfg || !key) return -1;
    const CfgField *f = find_setting(key); if (!f) return fail_msg(err, "unknown setting %s", key);
    if (is_project && f->proj_blk) return fail_msg(err, "setting %s cannot be set in project config", f->cli_key);
    char *v = bs_strdup(val ? val : ""); trim_ascii(v); char low[64]; lower_trim(v, low, sizeof(low));
    const char *k = f->cli_key; int rc = 0; bool ok = false; uint64_t uv = 0; char eb[32];
    if (!strcmp(k, "default_model")) {
        char lp[64], lm[160];
        if (resolve_localhost_model_alias(cfg, v, lp, sizeof(lp), lm, sizeof(lm))) {
            set_str(&cfg->provider, lp); set_str(&cfg->model, lm);
        } else {
            char *col = strchr(v, ':');
            if (col && col != v && (*col = '\0', !strcmp(v, "openrouter") || config_find_provider(cfg, v))) { if (!col[1]) rc = fail_msg(err, "%s: no model id", val); else { set_str(&cfg->provider, v); set_str(&cfg->model, col + 1); } }
            else { if (col) *col = ':'; set_str(&cfg->model, v); }
        }
    } else if (!strcmp(k, "permission_mode")) { ModeId m = parse_mode_id(v, &ok); if (!ok) rc = fail_msg(err, "unknown mode %s", v); else set_str(&cfg->mode, mode_id_name(m)); }
    else if (!strcmp(k, "reasoning_effort")) { if (!resolve_effort(v, eb, sizeof(eb))) rc = fail_msg(err, "unknown effort %s", v); else set_str(&cfg->effort, eb); }
    else if (!strcmp(k, "sandbox")) {
        if (!strcmp(low, "observe")) rc = fail_msg(err, "%s", "sandbox observe is not supported");
        else if (!v[0] || in3(low, "default", "enforce", NULL)) set_str(&cfg->sandbox, "");
        else { const char *cs = canonical_sandbox(v); if (!cs) rc = fail_msg(err, "unknown sandbox %s", v); else set_str(&cfg->sandbox, cs); }
    } else if (!strcmp(k, "sandbox_mode")) {
        if (!strcmp(low, "enforce")) set_str(&cfg->sandbox, ""); else if (!strcmp(low, "off")) set_str(&cfg->sandbox, "off"); else rc = fail_msg(err, "%s", "sandbox_mode must be enforce or off");
    } else if ((!strcmp(k, "update_channel") && !in3(v, "stable", "beta", NULL)) || (!strcmp(k, "harness_mode") && !in3(v, "ptc", "standard", NULL))) { rc = fail_msg(err, "invalid %s", k); }
    else if (!strcmp(k, "default_selected_permission")) { if (!in3(low, "allow", "deny", NULL)) rc = fail_msg(err, "%s", "must be allow or deny"); else set_str(&cfg->default_selected_permission, low); }
    else if (!strcmp(k, "vision_model")) set_str(&cfg->vision_model, (!low[0] || in3(low, "none", "off", NULL)) ? NULL : v);
    else if (!strcmp(k, "model_variant")) { if (!low[0] || in3(low, "off", "none", NULL)) set_str(&cfg->model_variant, ""); else if (in3(low, "nitro", "floor", "exacto")) set_str(&cfg->model_variant, low); else rc = fail_msg(err, "unknown variant %s", v); }
    else if (!strcmp(k, "fallback_models")) {
        if (!strcmp(low, "default")) { str_list_free(cfg->fallback_models, cfg->n_fallback_models); cfg->fallback_models = NULL; cfg->n_fallback_models = 0; cfg->has_explicit_fallback = false; }
        else if (in3(low, "none", "off", "[]")) { str_list_free(cfg->fallback_models, cfg->n_fallback_models); cfg->fallback_models = NULL; cfg->n_fallback_models = 0; cfg->has_explicit_fallback = true; }
        else {
            cfg->has_explicit_fallback = true; parse_csv(v, &cfg->fallback_models, &cfg->n_fallback_models);
            for (size_t i = 0; i < cfg->n_fallback_models; i++) {
                char lp[64], lm[160], joined[256];
                if (resolve_localhost_model_alias(cfg, cfg->fallback_models[i], lp, sizeof(lp), lm, sizeof(lm))) {
                    snprintf(joined, sizeof(joined), "%s:%s", lp, lm);
                    free(cfg->fallback_models[i]); cfg->fallback_models[i] = bs_strdup(joined);
                }
            }
        }
    } else if (!strcmp(k, "openrouter_models")) parse_csv(v, &cfg->openrouter_models, &cfg->n_openrouter_models);
    else if (!strcmp(k, "subagent_model") || !strcmp(k, "subagent_effort")) {
        bool eff = !strcmp(k, "subagent_effort"); char **mm = eff ? &cfg->subagent_effort_mode : &cfg->subagent_model_mode, **mv = eff ? &cfg->subagent_effort : &cfg->subagent_model;
        if (in3(v, "inherit", "same", NULL)) { set_str(mm, "inherit"); set_str(mv, NULL); } else if (!strcmp(v, "options")) set_str(mm, "options");
        else if (eff && !resolve_effort(v, eb, sizeof(eb))) rc = fail_msg(err, "unknown effort %s", v);
        else {
            char lp[64], lm[160], joined[256];
            const char *stored = eff ? eb : v;
            if (!eff && resolve_localhost_model_alias(cfg, v, lp, sizeof(lp), lm, sizeof(lm))) {
                snprintf(joined, sizeof(joined), "%s:%s", lp, lm);
                stored = joined;
            }
            set_str(mm, "fixed"); set_str(mv, stored);
        }
    } else if (!strcmp(k, "subagent_model_options") || !strcmp(k, "subagent_effort_options")) {
        bool eff = !strcmp(k, "subagent_effort_options"); SubagentOption **op = eff ? &cfg->subagent_effort_opts : &cfg->subagent_model_opts; size_t *np = eff ? &cfg->n_subagent_effort_opts : &cfg->n_subagent_model_opts;
        if (in3(low, "none", "off", "[]")) { subopts_free(*op, *np); *op = NULL; *np = 0; }
        else { Arena a; arena_init(&a, 2048); Json *arr = json_parse(&a, v, strlen(v), NULL, 0); if (!arr || arr->kind != J_ARR) rc = fail_msg(err, "%s", "expected JSON array"); else parse_subopts(arr, eff, op, np); arena_free(&a); }
    } else {
        char *base = (char *)cfg;
        if (f->kind == FK_STR) set_str((char **)(base + f->off), v);
        else if (f->kind == FK_BOOL || f->kind == FK_TRIBOOL) { if (!parse_bool_strict(v, &ok)) rc = fail_msg(err, "%s", "expected bool"); else if (f->kind == FK_BOOL) *(bool *)(base + f->off) = ok; else *(int *)(base + f->off) = ok ? 1 : 0; }
        else if (f->kind == FK_SIZE || f->kind == FK_U64) { if (!parse_u64_strict(v, &uv)) rc = fail_msg(err, "%s", "expected int"); else if (f->kind == FK_SIZE) *(size_t *)(base + f->off) = (size_t)uv; else *(uint64_t *)(base + f->off) = uv; }
    }
    free(v); return rc;
}
int setting_unset(BsConfig *cfg, const char *key, Buf *err) {
    if (!cfg || !key) return -1;
    const CfgField *f = find_setting(key); if (!f) return fail_msg(err, "unknown setting %s", key);
    const char *k = f->cli_key;
    if (!strcmp(k, "sandbox_mode")) set_str(&cfg->sandbox, "");
    else if (!strcmp(k, "fallback_models")) { str_list_free(cfg->fallback_models, cfg->n_fallback_models); cfg->fallback_models = NULL; cfg->n_fallback_models = 0; cfg->has_explicit_fallback = false; }
    else if (!strcmp(k, "openrouter_models")) { str_list_free(cfg->openrouter_models, cfg->n_openrouter_models); cfg->openrouter_models = NULL; cfg->n_openrouter_models = 0; }
    else if (!strcmp(k, "subagent_model")) { set_str(&cfg->subagent_model_mode, "inherit"); set_str(&cfg->subagent_model, NULL); }
    else if (!strcmp(k, "subagent_effort")) { set_str(&cfg->subagent_effort_mode, "inherit"); set_str(&cfg->subagent_effort, NULL); }
    else if (!strcmp(k, "subagent_model_options")) { subopts_free(cfg->subagent_model_opts, cfg->n_subagent_model_opts); cfg->subagent_model_opts = NULL; cfg->n_subagent_model_opts = 0; }
    else if (!strcmp(k, "subagent_effort_options")) { subopts_free(cfg->subagent_effort_opts, cfg->n_subagent_effort_opts); cfg->subagent_effort_opts = NULL; cfg->n_subagent_effort_opts = 0; }
    else field_reset(cfg, f);
    return 0;
}
int setting_get(const BsConfig *cfg, const char *key, Buf *out) {
    if (!cfg || !key || !out) return -1;
    const CfgField *f = find_setting(key); if (!f) return -1;
    const char *k = f->cli_key, *base = (const char *)cfg; Arena a; arena_init(&a, 2048);
    if (!strcmp(k, "sandbox_mode")) buf_puts(out, (cfg->sandbox && !strcmp(cfg->sandbox, "off")) ? "off" : "enforce");
    else if (!strcmp(k, "fallback_models")) { if (!cfg->has_explicit_fallback) buf_puts(out, "null"); else json_write(out, str_list_to_json(&a, cfg->fallback_models, cfg->n_fallback_models)); }
    else if (!strcmp(k, "openrouter_models")) json_write(out, str_list_to_json(&a, cfg->openrouter_models, cfg->n_openrouter_models));
    else if (!strcmp(k, "subagent_model") || !strcmp(k, "subagent_effort")) { bool e = !strcmp(k, "subagent_effort"); json_write(out, ser_subagent_obj(&a, e, e ? cfg->subagent_effort_mode : cfg->subagent_model_mode, e ? cfg->subagent_effort : cfg->subagent_model, NULL, 0)); }
    else if (!strcmp(k, "subagent_model_options")) json_write(out, ser_subopts(&a, cfg->subagent_model_opts, cfg->n_subagent_model_opts, false));
    else if (!strcmp(k, "subagent_effort_options")) json_write(out, ser_subopts(&a, cfg->subagent_effort_opts, cfg->n_subagent_effort_opts, true));
    else if (f->kind <= FK_OPT_STR) { const char *sv = *(const char *const *)(base + f->off); buf_puts(out, sv ? sv : "null"); }
    else if (f->kind == FK_BOOL) buf_puts(out, *(const bool *)(base + f->off) ? "true" : "false");
    else if (f->kind == FK_TRIBOOL) { int tb = *(const int *)(base + f->off); buf_puts(out, tb < 0 ? "null" : (tb ? "true" : "false")); }
    else if (f->kind == FK_SIZE) buf_printf(out, "%zu", *(const size_t *)(base + f->off));
    else if (f->kind == FK_U64) buf_printf(out, "%llu", (unsigned long long)*(const uint64_t *)(base + f->off));
    arena_free(&a); return 0;
}
void setting_show_all(const BsConfig *cfg, Buf *out) { if (!cfg || !out) return; Arena a; arena_init(&a, 8192); json_write(out, config_to_json(&a, cfg, true)); buf_push_c(out, '\n'); arena_free(&a); }

static void collect_key_envs(const BsConfig *cfg, const char *prov, char envs[][128], size_t *n) {
    *n = 0; if (!strcmp(prov, "openrouter")) { snprintf(envs[(*n)++], 128, "BS_OPENROUTER_API_KEY"); snprintf(envs[(*n)++], 128, "OPENROUTER_API_KEY"); return; }
    char norm[96]; size_t j = 0; for (size_t i = 0; prov[i] && j + 1 < sizeof(norm); i++) norm[j++] = isalnum((unsigned char)prov[i]) ? (char)toupper((unsigned char)prov[i]) : '_';
    norm[j] = '\0'; snprintf(envs[(*n)++], 128, "BS_%s_API_KEY", norm);
    const ProviderConfig *pc = config_find_provider(cfg, prov); const char *pe = (pc && pc->preset) ? provider_preset_env(pc->preset) : NULL;
    if (pc && pc->key_env && pc->key_env[0]) snprintf(envs[(*n)++], 128, "%s", pc->key_env);
    if (pe && *pe) snprintf(envs[(*n)++], 128, "%s", pe);
    if ((pe = provider_preset_env(prov)) && *pe) snprintf(envs[(*n)++], 128, "%s", pe);
}
static char *scan_harness_creds(const BsPaths *p, char envs[][128], size_t n_envs) {
    char hdir[PATH_MAX], def_bs[PATH_MAX], cred[PATH_MAX];
    if (!env_nonempty("BS_HARNESS_HOME", hdir, sizeof(hdir))) { path_join(def_bs, sizeof(def_bs), p->home, ".bs"); if (strcmp(p->bs_home, def_bs)) return NULL; path_join(hdir, sizeof(hdir), p->home, ".dsh"); }
    path_join(cred, sizeof(cred), hdir, ".credentials.yaml"); Buf raw; buf_init(&raw); if (read_file_buf(cred, BS_CFG_MAX_BYTES, &raw) != 0 || !raw.len) { buf_free(&raw); return NULL; }
    bool in_refs = false; char *found = NULL;
    for (char *cur = raw.data, *nl; cur && *cur && !found; cur = nl ? nl + 1 : NULL) {
        nl = strchr(cur, '\n'); if (nl) *nl = '\0'; else nl = NULL;
        size_t len = strlen(cur); if (len && cur[len - 1] == '\r') cur[--len] = '\0';
        if (cur[0] != ' ' && cur[0] != '\t' && cur[0] != '#' && cur[0]) in_refs = (!strncmp(cur, "refs:", 5) && (!cur[5] || isspace((unsigned char)cur[5])));
        else if (in_refs && (cur[0] == ' ' || cur[0] == '\t')) {
            trim_ascii(cur); char *col = (cur[0] && cur[0] != '#') ? strchr(cur, ':') : NULL;
            if (col) { *col = '\0'; char *k = cur, *v = col + 1; trim_ascii(k); trim_ascii(v); size_t vl = strlen(v); if (vl >= 2 && ((v[0] == '"' && v[vl - 1] == '"') || (v[0] == '\'' && v[vl - 1] == '\''))) { v[vl - 1] = '\0'; v++; } for (size_t i = 0; *v && i < n_envs; i++) if (!strcmp(k, envs[i])) { found = bs_strdup(v); break; } }
        }
    }
    buf_free(&raw); return found;
}
char *get_api_key(const BsConfig *cfg, const char *provider) {
    if (!provider || !*provider) return NULL;
    const ProviderConfig *pc = config_find_provider(cfg, provider); if (pc && pc->no_key) return NULL;
    char envs[8][128], tmp[1024]; size_t n_envs = 0; collect_key_envs(cfg, provider, envs, &n_envs);
    for (size_t i = 0; i < n_envs; i++) if (env_nonempty(envs[i], tmp, sizeof(tmp))) return bs_strdup(tmp);
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); const char *sv = json_str(parse_json_file(&a, p.keys_file), provider, NULL);
    char *res = NULL; if (sv) { res = bs_strdup(sv); trim_ascii(res); if (!*res) { free(res); res = NULL; } }
    arena_free(&a); return res ? res : scan_harness_creds(&p, envs, n_envs);
}
int save_api_key(const char *provider, const char *key) {
    if (!provider || !*provider || !key) return -1; else bs_ensure_home();
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = parse_json_file(&a, p.keys_file);
    char *tk = bs_strdup(key); trim_ascii(tk); json_obj_set(&a, kj, provider, json_new_str(&a, tk)); free(tk);
    int rc = write_json_file(p.keys_file, kj, 0600); arena_free(&a); return rc;
}
int remove_api_key(const char *provider, bool all) {
    if (!all && (!provider || !*provider)) return -1; else { BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = all ? json_new_obj(&a) : parse_json_file(&a, p.keys_file); if (!all) json_obj_del(kj, provider); int rc = write_json_file(p.keys_file, kj, 0600); arena_free(&a); return rc; }
}
void list_stored_key_providers(Buf *out) {
    if (!out) return; else { BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = parse_json_file(&a, p.keys_file); for (size_t i = 0; i < kj->u.obj.len; i++) if (kj->u.obj.items[i].val->kind == J_STR && kj->u.obj.items[i].val->u.str.len) buf_printf(out, "%s\n", kj->u.obj.items[i].key); arena_free(&a); }
}

static const PresetDef *find_preset(const char *name) { if (!name) return NULL; char b[64]; lower_trim(name, b, sizeof(b)); for (size_t i = 0; i < 7; i++) if (!strcmp(PRESETS[i].name, b)) return &PRESETS[i]; return NULL; }
const char *provider_preset_base(const char *name) { const PresetDef *d = find_preset(name); return d ? d->base_url : NULL; }
const char *provider_preset_env(const char *name)  { const PresetDef *d = find_preset(name); return d ? d->env_key : NULL; }
const char *provider_preset_api(const char *name)  { const PresetDef *d = find_preset(name); return d ? d->api : NULL; }
void split_model_target(const char *spec, const char *default_prov, char *out_prov, size_t pcap, char *out_model, size_t mcap) {
    const char *dp = (default_prov && *default_prov) ? default_prov : "openrouter", *col = spec ? strchr(spec, ':') : NULL;
    if (col && col != spec && col[1] && !memchr(spec, '/', (size_t)(col - spec)) && (size_t)(col - spec) < 64) {
        char p[64]; size_t pl = (size_t)(col - spec); memcpy(p, spec, pl); p[pl] = '\0'; const char *m = col + 1;
        bool known = !strcmp(p, "openrouter") || !strcmp(p, dp) || find_preset(p);
        bool tag = in3(m, "free", "nitro", "floor") || in3(m, "exacto", "online", "latest") || (isdigit((unsigned char)m[0]) && strchr(m, 'b'));
        if (known || (!tag && strcmp(dp, "ollama") && strcmp(dp, "lmstudio"))) { if (out_prov && pcap) snprintf(out_prov, pcap, "%s", p); if (out_model && mcap) snprintf(out_model, mcap, "%s", m); return; }
    }
    if (out_prov && pcap) snprintf(out_prov, pcap, "%s", dp);
    if (out_model && mcap) snprintf(out_model, mcap, "%s", spec ? spec : "");
}
static void catalog_id_into(const char *id, char *out, size_t cap) {
    snprintf(out, cap, "%s", id ? id : ""); static const char *const sfxs[] = { ":nitro", ":floor", ":exacto", ":online" };
    for (bool chg = true; chg; ) { chg = false; size_t len = strlen(out); for (size_t i = 0; i < 4; i++) { size_t xl = strlen(sfxs[i]); if (len >= xl && !memcmp(out + len - xl, sfxs[i], xl)) { out[len - xl] = '\0'; chg = true; break; } } }
}
void wire_model_id(const char *provider, const char *model, const char *variant, char *out, size_t cap) {
    if (!out || !cap) return; else if (!model || !*model) { out[0] = '\0'; return; }
    char cid[256], v[16]; catalog_id_into(model, cid, sizeof(cid)); lower_trim(variant, v, sizeof(v));
    if (!provider || strcmp(provider, "openrouter") || !v[0] || strcmp(cid, model) || ends_with(cid, ":free") || !in3(v, "nitro", "floor", "exacto")) snprintf(out, cap, "%s", model);
    else snprintf(out, cap, "%s:%s", model, v);
}
static const char *strip_local_prefix(const char *id) {
    if (!id) return "";
    if (!strncasecmp(id, "local/", 6) && id[6]) return id + 6;
    if (!strncasecmp(id, "balllvin/", 9) && id[9]) return id + 9;
    return id;
}
bool is_localhost_provider(const BsConfig *cfg, const char *provider) {
    if (!cfg || !provider || !*provider || !strcmp(provider, "openrouter")) return false;
    const ProviderConfig *pc = config_find_provider(cfg, provider);
    return pc && pc->base_url && is_loopback_url(pc->base_url);
}
void display_model_id(const BsConfig *cfg, const char *provider, const char *model, const char *variant, char *out, size_t cap) {
    if (!out || !cap) return;
    if (!model || !*model) { out[0] = '\0'; return; }
    if (is_localhost_provider(cfg, provider)) {
        snprintf(out, cap, "balllvin/%s", strip_local_prefix(model));
        return;
    }
    wire_model_id(provider, model, variant, out, cap);
}
static bool match_localhost_provider_model(const ProviderConfig *pc, const char *raw_spec, const char *base,
                                           char *out_prov, size_t pcap, char *out_model, size_t mcap) {
    if (!pc || !pc->name) return false;
    for (size_t j = 0; j < pc->n_models; j++) {
        const char *m = pc->models[j];
        if (!m || !*m) continue;
        if ((raw_spec && !strcmp(m, raw_spec)) || !strcmp(strip_local_prefix(m), base) || !strcasecmp(strip_local_prefix(m), base)) {
            if (out_prov && pcap) snprintf(out_prov, pcap, "%s", pc->name);
            if (out_model && mcap) snprintf(out_model, mcap, "%s", m);
            return true;
        }
    }
    return false;
}
bool resolve_localhost_model_alias(const BsConfig *cfg, const char *spec, char *out_prov, size_t pcap, char *out_model, size_t mcap) {
    if (!cfg || !spec || !*spec) return false;
    const char *col = strchr(spec, ':'), *sl = strchr(spec, '/');
    if (col && col != spec && (!sl || col < sl) && (size_t)(col - spec) < 64) {
        char prov[64]; size_t pl = (size_t)(col - spec); memcpy(prov, spec, pl); prov[pl] = '\0';
        const char *rest = col + 1;
        if (!is_localhost_provider(cfg, prov) || strncasecmp(rest, "balllvin/", 9) != 0 || !rest[9]) return false;
        const ProviderConfig *pc = config_find_provider(cfg, prov);
        if (match_localhost_provider_model(pc, rest, rest + 9, out_prov, pcap, out_model, mcap)) return true;
        if (out_prov && pcap) snprintf(out_prov, pcap, "%s", pc->name);
        if (out_model && mcap) snprintf(out_model, mcap, "%s", rest + 9);
        return true;
    }
    if (strncasecmp(spec, "balllvin/", 9) != 0 || !spec[9]) return false;
    const char *base = spec + 9;
    if (cfg->provider && is_localhost_provider(cfg, cfg->provider)) {
        const ProviderConfig *pc = config_find_provider(cfg, cfg->provider);
        if (match_localhost_provider_model(pc, spec, base, out_prov, pcap, out_model, mcap)) return true;
    }
    for (size_t i = 0; i < cfg->n_providers; i++) {
        const ProviderConfig *pc = &cfg->providers[i];
        if (!is_localhost_provider(cfg, pc->name)) continue;
        if (match_localhost_provider_model(pc, spec, base, out_prov, pcap, out_model, mcap)) return true;
    }
    return false;
}
void base_url_for_provider(const BsConfig *cfg, const char *provider, char *out, size_t cap) {
    if (!out || !cap) return; else if (!provider || !*provider || !strcmp(provider, "openrouter")) { snprintf(out, cap, "%s", BS_OPENROUTER_BASE); return; }
    const ProviderConfig *pc = config_find_provider(cfg, provider);
    if (pc && pc->base_url && pc->base_url[0]) { snprintf(out, cap, "%s", pc->base_url); return; }
    const char *pb = (pc && pc->preset) ? provider_preset_base(pc->preset) : NULL;
    snprintf(out, cap, "%s", pb ? pb : (provider_preset_base(provider) ? provider_preset_base(provider) : ""));
}

typedef struct { char *id; size_t ctx; bool vision, free; char levels[8][16]; size_t n_levels; } OrModelEntry;
static pthread_mutex_t g_or_mu = PTHREAD_MUTEX_INITIALIZER;
static OrModelEntry *g_or = NULL; static size_t g_or_n = 0; static time_t g_or_mtime = 0; static off_t g_or_size = -1;
static char g_or_path[PATH_MAX] = "";

static void ensure_or_cache_locked(void) {
    BsPaths p; bs_paths_get(&p); struct stat st;
    if (stat(p.model_cache, &st) != 0 || !S_ISREG(st.st_mode)) {
        for (size_t i = 0; i < g_or_n; i++) free(g_or[i].id);
        free(g_or); g_or = NULL; g_or_n = 0; g_or_mtime = 0; g_or_size = -1; g_or_path[0] = '\0';
        return;
    }
    if (!g_or || strcmp(g_or_path, p.model_cache) != 0 || st.st_mtime != g_or_mtime || st.st_size != g_or_size) {
        Buf raw; buf_init(&raw);
        if (read_file_buf(p.model_cache, BS_OR_CACHE_MAX_BYTES, &raw) == 0 && raw.len) {
            Arena a; arena_init(&a, 16384); const Json *arr = json_get(json_parse(&a, raw.data, raw.len, NULL, 0), "models");
            if (arr && arr->kind == J_ARR) {
                for (size_t i = 0; i < g_or_n; i++) free(g_or[i].id);
                free(g_or); g_or = (OrModelEntry *)calloc(arr->u.arr.len ? arr->u.arr.len : 1, sizeof(OrModelEntry)); g_or_n = 0;
                for (size_t i = 0; i < arr->u.arr.len; i++) {
                    const Json *it = arr->u.arr.items[i]; const char *id = json_str(it, "id", NULL); if (!id) continue;
                    OrModelEntry *e = &g_or[g_or_n++]; e->id = bs_strdup(id); e->ctx = (size_t)json_i64(it, "context", 0); e->vision = json_bool(it, "vision", false); e->free = json_bool(it, "free", false);
                    const Json *rf = json_get(it, "reasoning"), *ro = json_get(rf, "reasoning"); if (!ro && rf && rf->kind == J_OBJ) ro = rf;
                    const Json *se = json_get(ro, "supported_efforts"); bool mand = json_bool(ro, "mandatory", false);
                    for (size_t k = 0; se && se->kind == J_ARR && k < 7; k++) if (k || !mand) { const char *gw = k ? EFFORTS[k] : "none"; for (size_t j = 0; j < se->u.arr.len; j++) if (se->u.arr.items[j]->kind == J_STR && !strcmp(se->u.arr.items[j]->u.str.s, gw)) { snprintf(e->levels[e->n_levels++], 16, "%s", EFFORTS[k]); break; } }
                    if (e->n_levels == 1 && !strcmp(e->levels[0], "off")) e->n_levels = 0;
                }
                g_or_mtime = st.st_mtime; g_or_size = st.st_size; snprintf(g_or_path, sizeof(g_or_path), "%s", p.model_cache);
            }
            arena_free(&a);
        }
        buf_free(&raw);
    }
}
static const OrModelEntry *find_or_cached_locked(const char *cid) {
    ensure_or_cache_locked();
    for (size_t i = 0; i < g_or_n; i++) if (!strcmp(g_or[i].id, cid)) return &g_or[i];
    return NULL;
}
static const CuratedModel *find_curated(const char *cid) { for (size_t i = 0; i < 10; i++) if (!strcmp(CURATED[i].id, cid)) return &CURATED[i]; return NULL; }
static Json *parse_prov_raw(Arena *a, const BsConfig *cfg, const char *prov) { const ProviderConfig *pc = config_find_provider(cfg, prov); return (pc && pc->raw_json) ? json_parse(a, pc->raw_json, strlen(pc->raw_json), NULL, 0) : NULL; }
static int64_t prov_raw_i64(const BsConfig *cfg, const char *prov, const char *mk, const char *m) { Arena a; arena_init(&a, 2048); int64_t v = json_i64(json_get(parse_prov_raw(&a, cfg, prov), mk), m, 0); arena_free(&a); return v; }

size_t context_window_for(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return 262144; else { int64_t cw = prov_raw_i64(cfg, provider, "contextWindows", model); if (cw > 0) return (size_t)cw; }
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid); size_t c = oe ? oe->ctx : 0; pthread_mutex_unlock(&g_or_mu); if (c > 0) return c; else { const CuratedModel *cm = find_curated(cid); if (cm) return cm->ctx; } }
    return 262144;
}
size_t max_tokens_for(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return 32768; else { int64_t mt = prov_raw_i64(cfg, provider, "maxTokens", model); if (mt > 0) return (size_t)mt; }
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); const CuratedModel *cm = find_curated(cid); if (cm) return cm->max_tok; }
    return 32768;
}
bool model_supports_vision(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return false;
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid); bool hit = oe != NULL, vis = oe ? oe->vision : false; pthread_mutex_unlock(&g_or_mu); if (hit) return vis; else { const CuratedModel *cm = find_curated(cid); return cm ? cm->vision : false; } }
    Arena a; arena_init(&a, 2048); const Json *va = json_get(parse_prov_raw(&a, cfg, provider), "vision"); bool res = false;
    for (size_t i = 0; va && va->kind == J_ARR && i < va->u.arr.len; i++) if (va->u.arr.items[i]->kind == J_STR && !strcmp(va->u.arr.items[i]->u.str.s, model)) { res = true; break; }
    arena_free(&a); return res;
}
size_t model_reasoning_levels(const BsConfig *cfg, const char *provider, const char *model, char out[][16], size_t max_out) {
    if (!model || !out || !max_out) return 0;
    size_t n = 0;
    if (!provider || !strcmp(provider, "openrouter")) {
        char cid[256]; catalog_id_into(model, cid, sizeof(cid)); pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid);
        if (oe) { n = oe->n_levels < max_out ? oe->n_levels : max_out; for (size_t i = 0; i < n; i++) snprintf(out[i], 16, "%s", oe->levels[i]); }
        pthread_mutex_unlock(&g_or_mu);
        if (!n && !strcmp(cid, "nvidia/nemotron-3-ultra-550b-a55b:free")) { static const char *const s[] = { "off", "medium", "high" }; for (size_t i = 0; i < 3 && n < max_out; i++) snprintf(out[n++], 16, "%s", s[i]); }
        return n;
    }
    Arena a; arena_init(&a, 2048); Json *pj = parse_prov_raw(&a, cfg, provider);
    const Json *rl = json_get(json_get(pj, "reasoningLevels"), model), *ra = json_get(pj, "reasoning");
    if (rl && rl->kind == J_ARR && rl->u.arr.len) { for (size_t i = 0; i < 7 && n < max_out; i++) for (size_t j = 0; j < rl->u.arr.len; j++) if (rl->u.arr.items[j]->kind == J_STR && (!strcmp(rl->u.arr.items[j]->u.str.s, EFFORTS[i]) || (i == 0 && !strcmp(rl->u.arr.items[j]->u.str.s, "none")))) { snprintf(out[n++], 16, "%s", EFFORTS[i]); break; } }
    else if (ra && ra->kind == J_ARR) { for (size_t i = 0; i < ra->u.arr.len; i++) if (ra->u.arr.items[i]->kind == J_STR && !strcmp(ra->u.arr.items[i]->u.str.s, model)) { for (size_t j = 1; j <= 4 && n < max_out; j++) snprintf(out[n++], 16, "%s", EFFORTS[j]); break; } }
    arena_free(&a); return n;
}
int fetch_openrouter_models(const char *key, bool free_only, bool vision_only, Buf *out_json) {
    char auth[512]; HttpHeader hdrs[1]; size_t nh = 0;
    if (key && *key) { snprintf(auth, sizeof(auth), "Bearer %s", key); hdrs[0].name = "Authorization"; hdrs[0].value = auth; nh = 1; }
    HttpResponse resp; memset(&resp, 0, sizeof(resp));
    if (http_request("GET", BS_OPENROUTER_BASE "/models", hdrs, nh, NULL, 0, NULL, 10000, &resp) != 0 || resp.status < 200 || resp.status >= 300) { http_response_free(&resp); return -1; }
    Arena a; arena_init(&a, 32768); const Json *arr = json_get(json_parse(&a, resp.body.data ? resp.body.data : "", resp.body.len, NULL, 0), "data"); http_response_free(&resp);
    if (!arr || arr->kind != J_ARR) { arena_free(&a); return -1; }
    Json *cache_arr = json_new_arr(&a), *filt_arr = json_new_arr(&a);
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        const Json *it = arr->u.arr.items[i]; const char *id = json_str(it, "id", NULL); if (!id) continue;
        bool vis = false, tools = false, rparam = false, is_free = ends_with(id, ":free");
        const Json *mods = json_get(json_get(it, "architecture"), "input_modalities"), *sp = json_get(it, "supported_parameters");
        for (size_t j = 0; mods && mods->kind == J_ARR && j < mods->u.arr.len; j++) if (mods->u.arr.items[j]->kind == J_STR && !strcmp(mods->u.arr.items[j]->u.str.s, "image")) vis = true;
        for (size_t j = 0; sp && sp->kind == J_ARR && j < sp->u.arr.len; j++) if (sp->u.arr.items[j]->kind == J_STR) { const char *ps = sp->u.arr.items[j]->u.str.s; if (!strcmp(ps, "tools")) tools = true; if (in3(ps, "reasoning", "include_reasoning", "reasoning_effort")) rparam = true; }
        Json *row = json_new_obj(&a), *rf = json_new_obj(&a), *ro = json_get(it, "reasoning");
        json_obj_set(&a, row, "id", json_new_str(&a, id)); json_obj_set(&a, row, "context", json_new_num(&a, json_num(it, "context_length", 0)));
        json_obj_set(&a, row, "vision", json_new_bool(&a, vis)); json_obj_set(&a, row, "tools", json_new_bool(&a, tools)); json_obj_set(&a, row, "free", json_new_bool(&a, is_free));
        if (ro && ro->kind == J_OBJ) json_obj_set(&a, rf, "reasoning", ro);
        json_obj_set(&a, rf, "param", json_new_bool(&a, rparam)); json_obj_set(&a, row, "reasoning", rf); json_arr_push(&a, cache_arr, row);
        if ((!free_only || is_free) && (!vision_only || vis)) json_arr_push(&a, filt_arr, row);
    }
    Json *doc = json_new_obj(&a); json_obj_set(&a, doc, "at", json_new_num(&a, (double)now_ms())); json_obj_set(&a, doc, "v", json_new_num(&a, 2)); json_obj_set(&a, doc, "models", cache_arr);
    bs_ensure_home(); BsPaths p; bs_paths_get(&p); write_json_file(p.model_cache, doc, 0600);
    pthread_mutex_lock(&g_or_mu); g_or_mtime = 0; g_or_size = -1; pthread_mutex_unlock(&g_or_mu);
    if (out_json) { json_write(out_json, filt_arr); buf_push_c(out_json, '\n'); }
    arena_free(&a); return 0;
}
void list_curated_models(bool include_live, bool vision_only, Buf *out) {
    if (!out) return; else for (size_t i = 0; i < 10; i++) if (!vision_only || CURATED[i].vision) buf_printf(out, "%-42s ctx=%-8zu %s%s\n", CURATED[i].id, CURATED[i].ctx, CURATED[i].vision ? "vision " : "", CURATED[i].paid ? "paid" : "free");
    if (!include_live) return;
    char *key = get_api_key(NULL, "openrouter"); Buf tmp; buf_init(&tmp);
    if (fetch_openrouter_models(key, true, vision_only, &tmp) == 0) {
        Arena a; arena_init(&a, 8192); Json *arr = json_parse(&a, tmp.data, tmp.len, NULL, 0);
        for (size_t i = 0; arr && arr->kind == J_ARR && i < arr->u.arr.len; i++) { const Json *it = arr->u.arr.items[i]; const char *id = json_str(it, "id", ""); if (!find_curated(id)) buf_printf(out, "%-42s ctx=%-8lld %sfree\n", id, (long long)json_i64(it, "context", 0), json_bool(it, "vision", false) ? "vision " : ""); }
        arena_free(&a);
    }
    buf_free(&tmp); free(key);
}
void catalog_models_free(CatalogModel *items, size_t n) {
    if (!items) return;
    for (size_t i = 0; i < n; i++) { free(items[i].provider); free(items[i].id); }
    free(items);
}
static bool catalog_has_model(const CatalogModel *items, size_t start, size_t n, const char *id) {
    for (size_t i = start; i < n; i++) if (!strcmp(items[i].id, id)) return true;
    return false;
}
static void catalog_push_model(CatalogModel **items, size_t *n, size_t *cap, const char *prov, const char *id, size_t ctx, bool vision, bool paid) {
    if (!id || !*id) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *items = (CatalogModel *)realloc(*items, *cap * sizeof(CatalogModel)); }
    (*items)[(*n)++] = (CatalogModel){ bs_strdup(prov), bs_strdup(id), ctx, vision, paid };
}
void list_all_models(const BsConfig *cfg, const char *active_provider, CatalogModel **out_items, size_t *out_n) {
    if (!out_items || !out_n) return;
    *out_items = NULL; *out_n = 0;
    size_t cap = 0;
    const char *act = (active_provider && *active_provider) ? active_provider : (cfg && cfg->provider && *cfg->provider ? cfg->provider : "openrouter");
    size_t max_p = 2 + (cfg ? cfg->n_providers : 0), np = 0;
    const char **provs = (const char **)calloc(max_p, sizeof(char *));
    provs[np++] = act;
    if (strcmp(act, "openrouter") != 0) provs[np++] = "openrouter";
    if (cfg) {
        for (size_t i = 0; i < cfg->n_providers; i++) {
            const char *pn = cfg->providers[i].name;
            if (!pn || !*pn) continue;
            bool dup = false;
            for (size_t j = 0; j < np; j++) if (!strcmp(provs[j], pn)) { dup = true; break; }
            if (!dup) provs[np++] = pn;
        }
    }
    for (size_t pi = 0; pi < np; pi++) {
        const char *prov = provs[pi];
        size_t p_start = *out_n;
        if (!strcmp(prov, "openrouter")) {
            for (size_t i = 0; i < sizeof(CURATED) / sizeof(CURATED[0]); i++)
                catalog_push_model(out_items, out_n, &cap, prov, CURATED[i].id, CURATED[i].ctx, CURATED[i].vision, CURATED[i].paid);
            pthread_mutex_lock(&g_or_mu);
            ensure_or_cache_locked();
            if (cfg) {
                for (size_t i = 0; i < cfg->n_openrouter_models; i++) {
                    const char *id = cfg->openrouter_models[i];
                    if (!id || !*id || catalog_has_model(*out_items, p_start, *out_n, id)) continue;
                    const OrModelEntry *oe = NULL;
                    for (size_t j = 0; j < g_or_n; j++) if (!strcmp(g_or[j].id, id)) { oe = &g_or[j]; break; }
                    catalog_push_model(out_items, out_n, &cap, prov, id,
                                       oe && oe->ctx ? oe->ctx : 262144,
                                       oe ? oe->vision : false,
                                       oe ? !oe->free : !ends_with(id, ":free"));
                }
            }
            for (size_t i = 0; i < g_or_n; i++) {
                if (!catalog_has_model(*out_items, p_start, *out_n, g_or[i].id))
                    catalog_push_model(out_items, out_n, &cap, prov, g_or[i].id, g_or[i].ctx, g_or[i].vision, !g_or[i].free);
            }
            pthread_mutex_unlock(&g_or_mu);
        } else {
            const ProviderConfig *pc = config_find_provider(cfg, prov);
            if (pc) {
                for (size_t i = 0; i < pc->n_models; i++) {
                    const char *id = pc->models[i];
                    if (!id || !*id || catalog_has_model(*out_items, p_start, *out_n, id)) continue;
                    catalog_push_model(out_items, out_n, &cap, prov, id,
                                       context_window_for(cfg, prov, id),
                                       model_supports_vision(cfg, prov, id), false);
                }
            }
        }
    }
    free(provs);
}
static void sweep_dir_older(const char *dir, time_t cutoff) {
    DIR *dp = opendir(dir); if (!dp) return;
    for (struct dirent *ent; (ent = readdir(dp)) != NULL; ) {
        if (strcmp(ent->d_name, ".") && strcmp(ent->d_name, "..")) {
            char path[PATH_MAX]; path_join(path, sizeof(path), dir, ent->d_name); struct stat st;
            if (path[0] && lstat(path, &st) == 0) { if (S_ISDIR(st.st_mode)) { sweep_dir_older(path, cutoff); rmdir(path); } else if (S_ISREG(st.st_mode) && st.st_mtime < cutoff) unlink(path); }
        }
    }
    closedir(dp);
}
void sweep_kv_cache(uint64_t ttl_hours) {
    if (!ttl_hours) return; else { time_t now = time(NULL); uint64_t secs = ttl_hours > (UINT64_MAX / 3600ULL) ? UINT64_MAX : ttl_hours * 3600ULL; if ((uint64_t)now > secs) { time_t cutoff = (time_t)((uint64_t)now - secs); BsPaths p; bs_paths_get(&p); sweep_dir_older(p.kv_cache, cutoff); sweep_dir_older(p.kv_cache_splash, cutoff); } }
}
