#include "bs.h"

const char *const bs_cfg_efforts[8] = { "off", "minimal", "low", "medium", "high", "xhigh", "max", "auto" };

static void set_str(char **dst, const char *val) { char *d = val ? bs_strdup(val) : NULL; free(*dst); *dst = d; }
static void clear_str_list(char ***p, size_t *n) { str_list_free(*p, *n); *p = NULL; *n = 0; }
static bool env_nonempty(const char *name, char *out, size_t cap) { const char *v = getenv(name); if (!v) return false; char *t = bs_strdup(v); if (!t) return false; trim_ascii(t); bool ok = (*t != '\0'); if (ok && out && cap) snprintf(out, cap, "%s", t); free(t); return ok; }
static bool parse_bool_strict(const char *s, bool *out) { char b[32]; bs_cfg_lower_trim(s, b, sizeof(b)); if (!strcmp(b, "1") || !strcmp(b, "true") || !strcmp(b, "yes") || !strcmp(b, "on")) { *out = true; return true; } if (!strcmp(b, "0") || !strcmp(b, "false") || !strcmp(b, "no") || !strcmp(b, "off")) { *out = false; return true; } return false; }
static bool parse_u64_strict(const char *s, uint64_t *out) { if (!s) return false; while (isspace((unsigned char)*s)) s++; size_t n = strlen(s); while (n > 0 && isspace((unsigned char)s[n - 1])) n--; if (!n || n >= 64 || s[0] == '-') return false; char b[64]; memcpy(b, s, n); b[n] = '\0'; errno = 0; char *ep = NULL; unsigned long long v = strtoull(b, &ep, 10); if (errno || !ep || *ep) return false; *out = (uint64_t)v; return true; }
static void kv_list_free(HttpHeader *kv, size_t n) { for (size_t i = 0; kv && i < n; i++) { free((void *)kv[i].name); free((void *)kv[i].value); } free(kv); }
static void subopts_free(SubagentOption *o, size_t n) { for (size_t i = 0; o && i < n; i++) { free(o[i].name); free(o[i].model); free(o[i].effort); free(o[i].note); } free(o); }

void bs_paths_get(BsPaths *out) {
    if (!out) return; else memset(out, 0, sizeof(*out));
    if (!env_nonempty("HOME", out->home, sizeof(out->home))) snprintf(out->home, sizeof(out->home), ".");
    if (!env_nonempty("BS_HOME", out->bs_home, sizeof(out->bs_home))) bs_cfg_path_join(out->bs_home, sizeof(out->bs_home), out->home, ".bs");
    static const struct { size_t off; const char *rel; } map[] = {
        { offsetof(BsPaths, sessions_dir), "sessions" }, { offsetof(BsPaths, config_file), "config.json" }, { offsetof(BsPaths, keys_file), "keys.json" }, { offsetof(BsPaths, peer_tokens_file), "peer-tokens.json" },
        { offsetof(BsPaths, peerd_cert), "peerd-cert.pem" }, { offsetof(BsPaths, peerd_key), "peerd-key.pem" }, { offsetof(BsPaths, model_cache), "cache/openrouter-models.json" },
        { offsetof(BsPaths, update_cache), "cache/update-check.json" }, { offsetof(BsPaths, session_titles), "session-titles.json" }, { offsetof(BsPaths, logs_dir), "logs" }, { offsetof(BsPaths, kv_cache), "kv-cache" }, { offsetof(BsPaths, kv_cache_splash), "kv-cache-splash" },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) bs_cfg_path_join((char *)out + map[i].off, PATH_MAX, out->bs_home, map[i].rel);
}
void bs_ensure_home(void) {
    BsPaths p; bs_paths_get(&p); char sk[PATH_MAX], ca[PATH_MAX]; bs_cfg_path_join(sk, sizeof(sk), p.bs_home, "skills"); bs_cfg_path_join(ca, sizeof(ca), p.bs_home, "cache");
    const char *dirs[] = { p.bs_home, p.sessions_dir, p.logs_dir, sk, ca, p.kv_cache };
    for (size_t i = 0; i < 6; i++) { ensure_dir_p(dirs[i], 0700); chmod(dirs[i], 0700); }
}

ModeId parse_mode_id(const char *s, bool *ok) {
    char b[64]; bs_cfg_lower_trim(s, b, sizeof(b)); ModeId m = MODE_ASK; bool hit = true;
    if (bs_cfg_in3(b, "plan", "read-only", "readonly")) m = MODE_PLAN;
    else if (bs_cfg_in3(b, "ask", "default", "normal")) m = MODE_ASK;
    else if (bs_cfg_in3(b, "auto", "agent", "acceptedits") || !strcmp(b, "accept-edits")) m = MODE_AUTO;
    else if (bs_cfg_in3(b, "dont-ask", "dontask", NULL)) m = MODE_DONT_ASK;
    else if (bs_cfg_in3(b, "always-approve", "alwaysapprove", "yolo") || bs_cfg_in3(b, "bypasspermissions", "bypass-permissions", "danger-full-access") || !strcmp(b, "full-access")) m = MODE_ALWAYS_APPROVE;
    else hit = false;
    if (ok) *ok = hit;
    return m;
}
const char *mode_id_name(ModeId m) { static const char *const n[] = { "ask", "plan", "auto", "dont-ask", "always-approve" }; return (m >= MODE_ASK && m <= MODE_ALWAYS_APPROVE) ? n[m] : "ask"; }
ModeId next_mode_id(ModeId m) { return m == MODE_ASK ? MODE_PLAN : m == MODE_PLAN ? MODE_AUTO : m == MODE_AUTO ? MODE_ALWAYS_APPROVE : m == MODE_ALWAYS_APPROVE ? MODE_ASK : MODE_PLAN; }
static const char *canonical_sandbox(const char *s) {
    char b[64]; bs_cfg_lower_trim(s, b, sizeof(b));
    if (bs_cfg_in3(b, "workspace", "workspace-write", NULL)) return "workspace";
    if (bs_cfg_in3(b, "read-only", "readonly", NULL)) return "read-only";
    return !strcmp(b, "strict") ? "strict" : (bs_cfg_in3(b, "off", "none", "danger-full-access") || !strcmp(b, "full-access")) ? "off" : NULL;
}
SandboxPreset resolve_sandbox_preset(const char *sandbox_str, ModeId mode, bool *strict_out) {
    const char *cs = canonical_sandbox(sandbox_str); if (strict_out) *strict_out = (cs && !strcmp(cs, "strict"));
    if (mode == MODE_PLAN) return SANDBOX_READ_ONLY; else if (mode == MODE_ALWAYS_APPROVE) return SANDBOX_DANGER_FULL_ACCESS;
    return (cs && !strcmp(cs, "off")) ? SANDBOX_DANGER_FULL_ACCESS : (cs && (!strcmp(cs, "read-only") || !strcmp(cs, "strict"))) ? SANDBOX_READ_ONLY : SANDBOX_WORKSPACE_WRITE;
}
const char *sandbox_preset_name(SandboxPreset p) { return p == SANDBOX_READ_ONLY ? "read-only" : p == SANDBOX_DANGER_FULL_ACCESS ? "danger-full-access" : "workspace-write"; }
bool resolve_effort(const char *s, char *out, size_t cap) {
    if (!s || !out || !cap) return false;
    char b[32]; bs_cfg_lower_trim(s, b, sizeof(b));
    if (!b[0] || !strcmp(b, "default")) { out[0] = '\0'; return true; }
    const char *r = !strcmp(b, "none") ? "off"
                  : (!strcmp(b, "x-high") || !strcmp(b, "extra-high") || !strcmp(b, "x_high")) ? "xhigh"
                  : b;
    for (size_t i = 0; i < 8; i++) if (!strcmp(r, bs_cfg_efforts[i])) { snprintf(out, cap, "%s", r); return true; }
    return false;
}

int bs_cfg_write_json_file(const char *path, const Json *v, mode_t mode) {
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
    if (!arr || arr->kind != J_ARR) return; else clear_str_list(out, out_n);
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
    { "max_agents", "maxAgents", "maxAgents,max_concurrent_agents", FK_SIZE, offsetof(BsConfig, max_agents), NULL, 5, false },
    { "max_total_agents", "maxTotalAgents", "maxTotalAgents,max_bscode_agents", FK_SIZE, offsetof(BsConfig, max_total_agents), NULL, 20, false },
    { "remote_host", "remoteHost", "remoteHost", FK_STR, offsetof(BsConfig, remote_host), NULL, 0, true },
    { "kv_cache_ttl", "kvCacheTtl", "kvCacheTtl", FK_U64, offsetof(BsConfig, kv_cache_ttl), NULL, 24, false },
    { "compact_threshold", "compactThreshold", "compactThreshold", FK_SIZE, offsetof(BsConfig, compact_threshold), NULL, BS_COMPACT_TARGET_TOKENS, false },
    { "auto_continue", "autoContinue", "autoContinue,max_auto_continue", FK_SIZE, offsetof(BsConfig, auto_continue), NULL, 5, false },
    { "auto_update", "updateCheck", "updateCheck,check_for_updates,update_check", FK_BOOL, offsetof(BsConfig, update_check), NULL, 1, true },
    { "update_channel", "updateChannel", "updateChannel", FK_STR, offsetof(BsConfig, update_channel), "stable", 0, true },
    { "harness", "harness", "agent_harness,agentHarness", FK_STR, offsetof(BsConfig, harness), "native", 0, false },
    { "harness_mode", "harnessMode", "harnessMode", FK_STR, offsetof(BsConfig, harness_mode), "ptc", 0, true },
    { "team", "team", "agentTeam,agent_team", FK_BOOL, offsetof(BsConfig, team), NULL, 1, false },
    { "web_search", "webTools", "webTools,web_tools", FK_TRIBOOL, offsetof(BsConfig, web_tools), NULL, (uint64_t)-1, true },
    { "web_model", "webModel", "webModel", FK_STR, offsetof(BsConfig, web_model), "", 0, false },
    { "sandbox", "sandbox", "", FK_STR, offsetof(BsConfig, sandbox), "", 0, true },
    { "sandbox_mode", NULL, "", FK_SPECIAL, 0, NULL, 0, true },
    { "tool_network", "toolNetwork", "toolNetwork,network_access", FK_BOOL, offsetof(BsConfig, tool_network), NULL, 0, true },
    { "rules", "rules", "append_system_prompt,instructions", FK_STR, offsetof(BsConfig, rules), "", 0, true },
    { "show_thinking_blocks", "showThinking", "showThinking,show_thinking,thinking", FK_BOOL, offsetof(BsConfig, show_thinking), NULL, 1, false },
    { "reasoning_display", "reasoningDisplay", "reasoning,thinking_display,reasoningDisplay", FK_STR, offsetof(BsConfig, reasoning_display), "collapsed", 0, false },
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
    free(cfg->providers); free(cfg->peers); free(cfg->mcp_servers); harness_cfg_free(cfg->harnesses, cfg->n_harnesses); kv_list_free(cfg->harness_loras, cfg->n_harness_loras); free(cfg->lora_override); str_list_free(cfg->openrouter_models, cfg->n_openrouter_models);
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
            else if (f->kind == FK_SIZE && v->kind == J_NUM && isfinite(v->u.num) && v->u.num >= 0 && v->u.num < (double)SIZE_MAX) *(size_t *)(base + f->off) = (size_t)v->u.num;
            else if (f->kind == FK_U64 && v->kind == J_NUM && isfinite(v->u.num) && v->u.num >= 0 && v->u.num < 18446744073709551616.0) *(uint64_t *)(base + f->off) = (uint64_t)v->u.num;
        }
    }
    const Json *fb = json_get(root, "fallbackModels");
    if (fb && fb->kind == J_NULL) { clear_str_list(&cfg->fallback_models, &cfg->n_fallback_models); cfg->has_explicit_fallback = false; }
    else if (fb && fb->kind == J_ARR) { cfg->has_explicit_fallback = true; json_parse_str_list(fb, &cfg->fallback_models, &cfg->n_fallback_models); }
    json_parse_str_list(json_get(root, "openrouterModels"), &cfg->openrouter_models, &cfg->n_openrouter_models);
    parse_subagent_obj(json_get(root, "subagentModel"), false, &cfg->subagent_model_mode, &cfg->subagent_model, &cfg->subagent_model_opts, &cfg->n_subagent_model_opts);
    parse_subagent_obj(json_get(root, "subagentEffort"), true, &cfg->subagent_effort_mode, &cfg->subagent_effort, &cfg->subagent_effort_opts, &cfg->n_subagent_effort_opts);
    if (json_get(root, "reasoningDisplay")) {
        bool ok = false; uint8_t rm = harness_parse_reasoning(cfg->reasoning_display, false, &ok);
        set_str(&cfg->reasoning_display, ok ? harness_reasoning_name(rm) : "collapsed");
        cfg->show_thinking = strcmp(cfg->reasoning_display, "hidden") != 0;
    } else if (json_get(root, "showThinking")) {
        if (!cfg->show_thinking) set_str(&cfg->reasoning_display, "hidden");
        else if (cfg->reasoning_display && !strcmp(cfg->reasoning_display, "hidden")) set_str(&cfg->reasoning_display, "collapsed");
    }
    bs_harness_loras_parse(cfg, json_get(root, "harnessLoras"));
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
            if (st && st->kind == J_OBJ) { int64_t rp = json_i64(st, "remotePort", 0), lp = json_i64(st, "localPort", 0); pc->has_tunnel = true; pc->tunnel_host = bs_strdup(json_str(st, "host", "")); if (json_str(st, "remoteHost", NULL)) pc->tunnel_remote_host = bs_strdup(json_str(st, "remoteHost", "")); pc->tunnel_remote_port = (rp > 0 && rp <= 65535) ? (uint16_t)rp : 0; pc->tunnel_local_port = (lp > 0 && lp <= 65535) ? (uint16_t)lp : 0; }
            Buf rb; buf_init(&rb); json_write(&rb, pv); pc->raw_json = buf_take(&rb, NULL);
        }
    }
    if (peers && peers->kind == J_OBJ && peers->u.obj.len) { cfg->peers = (PeerConfig *)calloc(peers->u.obj.len, sizeof(PeerConfig)); for (size_t i = 0; i < peers->u.obj.len; i++) { const Json *pv = peers->u.obj.items[i].val; if (pv->kind == J_OBJ) { PeerConfig *pr = &cfg->peers[cfg->n_peers++]; pr->name = bs_strdup(peers->u.obj.items[i].key); apply_stroffs(pv, pr, PEER_STRS, 5); pr->auto_sync = json_bool(pv, "autoSync", false); pr->last_sync_at = (uint64_t)json_i64(pv, "lastSyncAt", 0); } } }
    if (mcps && mcps->kind == J_OBJ && mcps->u.obj.len) { cfg->mcp_servers = (McpServerConfig *)calloc(mcps->u.obj.len, sizeof(McpServerConfig)); for (size_t i = 0; i < mcps->u.obj.len; i++) { const Json *mv = mcps->u.obj.items[i].val; if (mv->kind == J_OBJ) { McpServerConfig *mc = &cfg->mcp_servers[cfg->n_mcp_servers++]; mc->name = bs_strdup(mcps->u.obj.items[i].key); apply_stroffs(mv, mc, MCP_STRS, 3); json_parse_str_list(json_get(mv, "args"), &mc->args, &mc->n_args); json_parse_kv(json_get(mv, "env"), &mc->env, &mc->n_env); json_parse_kv(json_get(mv, "headers"), &mc->headers, &mc->n_headers); mc->enabled = json_bool(mv, "enabled", true); } } }
    if (perms && perms->kind == J_OBJ) { json_parse_str_list(json_get(perms, "allow"), &cfg->allow_rules, &cfg->n_allow_rules); json_parse_str_list(json_get(perms, "deny"), &cfg->deny_rules, &cfg->n_deny_rules); }
    harness_cfg_parse(json_get(root, "harnesses"), &cfg->harnesses, &cfg->n_harnesses);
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
    for (size_t i = 0; i < cfg->n_mcp_servers; i++) { const McpServerConfig *mc = &cfg->mcp_servers[i]; Json *mo = json_new_obj(a); ser_stroffs(a, mo, mc, MCP_STRS, 3); if (mc->n_args) json_obj_set(a, mo, "args", str_list_to_json(a, mc->args, mc->n_args)); if (mc->n_env) json_obj_set(a, mo, "env", kv_to_json(a, mc->env, mc->n_env, mask)); if (mc->n_headers) json_obj_set(a, mo, "headers", kv_to_json(a, mc->headers, mc->n_headers, mask)); json_obj_set(a, mo, "enabled", json_new_bool(a, mc->enabled)); json_obj_set(a, mcps, mc->name, mo); }
    json_obj_set(a, root, "mcpServers", mcps); json_obj_set(a, perms, "allow", str_list_to_json(a, cfg->allow_rules, cfg->n_allow_rules)); json_obj_set(a, perms, "deny", str_list_to_json(a, cfg->deny_rules, cfg->n_deny_rules)); json_obj_set(a, root, "permissions", perms);
    if (cfg->n_harness_loras) json_obj_set(a, root, "harnessLoras", kv_to_json(a, cfg->harness_loras, cfg->n_harness_loras, false));
    if (cfg->n_harnesses) {
        Json *hj = harness_cfg_to_json(a, cfg->harnesses, cfg->n_harnesses);
        if (hj && hj->u.obj.len) json_obj_set(a, root, "harnesses", hj);
    }
    return root;
}

static Json *parse_json_file(Arena *a, const char *path) { Json *j = json_parse_file_obj(a, path, BS_CFG_MAX_BYTES); return j ? j : json_new_obj(a); }
static bool is_proj_blocked_json(const char *k) {
    if (bs_cfg_in3(k, "providers", "peers", "mcpServers") || bs_cfg_in3(k, "permissions", "harnesses", NULL)) return true;
    for (size_t i = 0; i < N_CFG_FIELDS; i++) if (CFG_FIELDS[i].proj_blk && CFG_FIELDS[i].json_key && !strcmp(k, CFG_FIELDS[i].json_key)) return true;
    return false;
}
static bool find_project_config(const char *cwd, const char *home, char *out, size_t cap) {
    char cur[PATH_MAX], hreal[PATH_MAX], cand[PATH_MAX];
    if (cwd && cwd[0]) { if (!realpath(cwd, cur)) normalize_lexical_path(cwd, cur, sizeof(cur)); } else if (!getcwd(cur, sizeof(cur))) return false;
    if (home && home[0]) { if (!realpath(home, hreal)) normalize_lexical_path(home, hreal, sizeof(hreal)); } else hreal[0] = '\0';
    for (struct stat st; !(hreal[0] && !strcmp(cur, hreal)); ) {
        bs_cfg_path_join(cand, sizeof(cand), strcmp(cur, "/") ? cur : "", ".bs/config.json");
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
        { "BS_MAX_TOTAL_AGENTS", "max_total_agents" }, { "BS_REMOTE_HOST", "remote_host" },
        { "BS_KV_CACHE_TTL", "kv_cache_ttl" }, { "BS_COMPACT_THRESHOLD", "compact_threshold" }, { "BS_AGENTS_SKILLS", "agents_skills" }, { "BSCODE_UPDATE_CHANNEL", "update_channel" },
    };
    char buf[512]; bool b;
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (env_nonempty(map[i].env, buf, sizeof(buf))) setting_apply(cfg, map[i].key, buf, false, NULL);
    if (env_nonempty("BS_MODEL", buf, sizeof(buf))) setting_apply(cfg, "default_model", buf, false, NULL);
    if (env_nonempty("BS_HARNESS", buf, sizeof(buf)) && setting_apply(cfg, "harness", buf, false, NULL) == 0) cfg->harness_explicit = true;
    if (env_nonempty("BS_LORA", buf, sizeof(buf)) && bs_lora_valid(buf)) set_str(&cfg->lora_override, !strcasecmp(buf, "inherit") ? NULL : buf);
    if (env_nonempty("BS_REASONING_DISPLAY", buf, sizeof(buf))) setting_apply(cfg, "reasoning_display", buf, false, NULL);
    if (env_nonempty("BSCODE_NO_UPDATE_CHECK", buf, sizeof(buf)) && parse_bool_strict(buf, &b) && b) cfg->update_check = false;
}
static void load_user_file(BsConfig *cfg, const char *path) { Buf raw; buf_init(&raw); if (read_file_buf(path, BS_CFG_MAX_BYTES, &raw) == 0 && raw.len) { Arena a; arena_init(&a, 8192); Json *j = json_parse(&a, raw.data, raw.len, NULL, 0); if (j && j->kind == J_OBJ) { cfg->raw_user_json = bs_strdup(raw.data); config_apply_json(cfg, j, false); } arena_free(&a); } buf_free(&raw); }
int config_load(BsConfig *cfg, const char *cwd, bool include_project) {
    if (!cfg) return -1; else config_init_defaults(cfg);
    BsPaths p; bs_paths_get(&p); load_user_file(cfg, p.config_file); harness_discover_plugins(cfg); char ppath[PATH_MAX];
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
    for (size_t i = 0; i < ex->u.obj.len; i++) { const char *k = ex->u.obj.items[i].key; if (!json_get(out, k) && !json_get(def_j, k) && strcmp(k, "fallbackModels") && strcmp(k, "visionModel") && strcmp(k, "webTools") && strcmp(k, "peers") && strcmp(k, "harnesses") && strcmp(k, "harnessLoras")) json_obj_set(&a, out, k, ex->u.obj.items[i].val); }
    int rc = bs_cfg_write_json_file(p.config_file, out, 0600); arena_free(&a); return rc;
}
int config_save_project(const BsConfig *cfg, const char *cwd) {
    if (!cfg) return -1;
    char target[PATH_MAX], cbuf[PATH_MAX];
    if (cfg->project_file && cfg->project_file[0]) snprintf(target, sizeof(target), "%s", cfg->project_file);
    else { if (!cwd || !cwd[0]) { if (!getcwd(cbuf, sizeof(cbuf))) return -1; cwd = cbuf; } bs_cfg_path_join(target, sizeof(target), strcmp(cwd, "/") ? cwd : "", ".bs/config.json"); if (!target[0]) return -1; }
    BsPaths p; bs_paths_get(&p); BsConfig ucfg; config_init_defaults(&ucfg); load_user_file(&ucfg, p.config_file);
    Arena a; arena_init(&a, 8192); Json *cj = config_to_json(&a, cfg, false), *uj = config_to_json(&a, &ucfg, false), *proj = parse_json_file(&a, target); config_free(&ucfg);
    for (size_t i = 0; i < cj->u.obj.len; i++) { const char *k = cj->u.obj.items[i].key; if (!is_proj_blocked_json(k) && strcmp(k, "harnessLoras") != 0) { const Json *uv = json_get(uj, k); if (!uv || !json_equal(cj->u.obj.items[i].val, uv) || json_get(proj, k)) json_obj_set(&a, proj, k, cj->u.obj.items[i].val); } }
    bs_harness_loras_merge_project(&a, proj, json_get(cj, "harnessLoras"), json_get(uj, "harnessLoras"));
    if (!cfg->vision_model && !json_get(uj, "visionModel")) json_obj_del(proj, "visionModel");
    if (!cfg->has_explicit_fallback && !json_get(uj, "fallbackModels")) json_obj_del(proj, "fallbackModels");
    if (cfg->web_tools < 0 && !json_get(uj, "webTools")) json_obj_del(proj, "webTools");
    int rc = bs_cfg_write_json_file(target, proj, 0600); arena_free(&a); return rc;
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
    const CfgField *f = find_setting(cli_key); if (!f) return -1;
    const char *jk = f->json_key ? f->json_key : (!strcmp(f->cli_key, "sandbox_mode") ? "sandbox" : NULL);
    if (!jk) return -1;
    BsPaths p; bs_paths_get(&p); char target[PATH_MAX];
    if (!find_project_config(cwd, p.home, target, sizeof(target))) return 0;
    struct stat st; if (stat(target, &st) == 0 && S_ISREG(st.st_mode) && st.st_size == 0) return 0;
    Arena a; arena_init(&a, 4096);
    Json *proj = json_parse_file_obj(&a, target, BS_CFG_MAX_BYTES);
    if (!proj) { arena_free(&a); return -1; }
    if (!json_get(proj, jk)) { arena_free(&a); return 0; }
    json_obj_del(proj, jk);
    int rc = bs_cfg_write_json_file(target, proj, 0600); arena_free(&a); return rc;
}
static void parse_csv(const char *val, char ***out, size_t *out_n) {
    clear_str_list(out, out_n);
    for (const char *p = val; *p; ) { const char *c = strchr(p, ','); size_t len = c ? (size_t)(c - p) : strlen(p); char *it = (char *)malloc(len + 1); memcpy(it, p, len); it[len] = '\0'; trim_ascii(it); if (*it) { *out = (char **)realloc(*out, (*out_n + 1) * sizeof(char *)); (*out)[(*out_n)++] = it; } else free(it); if (!c) break; else p = c + 1; }
}
static int fail_msg(Buf *err, const char *fmt, const char *arg) { if (err) buf_printf(err, fmt, arg); return -1; }
static const char *rewrite_local_alias(const BsConfig *cfg, const char *s, char out[256]) {
    char lp[64], lm[160];
    if (!resolve_localhost_model_alias(cfg, s, lp, sizeof(lp), lm, sizeof(lm))) return s;
    snprintf(out, 256, "%s:%s", lp, lm); return out;
}

int setting_apply(BsConfig *cfg, const char *key, const char *val, bool is_project, Buf *err) {
    if (!cfg || !key) return -1;
    const CfgField *f = find_setting(key); if (!f) return fail_msg(err, "unknown setting %s", key);
    if (is_project && f->proj_blk) return fail_msg(err, "setting %s cannot be set in project config", f->cli_key);
    char *v = bs_strdup(val ? val : ""); trim_ascii(v); char low[64]; bs_cfg_lower_trim(v, low, sizeof(low));
    const char *k = f->cli_key; int rc = 0; bool ok = false; uint64_t uv = 0; char eb[32];
    if (!strcmp(k, "default_model")) {
        char lp[64], lm[160];
        if (resolve_localhost_model_alias(cfg, v, lp, sizeof(lp), lm, sizeof(lm))) { set_str(&cfg->provider, lp); set_str(&cfg->model, lm); } else {
            char *col = strchr(v, ':');
            if (col && col != v && (*col = '\0', !strcmp(v, "openrouter") || config_find_provider(cfg, v))) { if (!col[1]) rc = fail_msg(err, "%s: no model id", val); else { set_str(&cfg->provider, v); set_str(&cfg->model, col + 1); } }
            else { if (col) *col = ':'; set_str(&cfg->model, v); }
        }
    } else if (!strcmp(k, "permission_mode")) { ModeId m = parse_mode_id(v, &ok); if (!ok) rc = fail_msg(err, "unknown mode %s", v); else set_str(&cfg->mode, mode_id_name(m)); }
    else if (!strcmp(k, "reasoning_effort")) { if (!resolve_effort(v, eb, sizeof(eb))) rc = fail_msg(err, "unknown effort %s", v); else set_str(&cfg->effort, eb); }
    else if (!strcmp(k, "sandbox")) {
        if (!strcmp(low, "observe")) rc = fail_msg(err, "%s", "sandbox observe is not supported");
        else if (!v[0] || bs_cfg_in3(low, "default", "enforce", NULL)) set_str(&cfg->sandbox, "");
        else { const char *cs = canonical_sandbox(v); if (!cs) rc = fail_msg(err, "unknown sandbox %s", v); else set_str(&cfg->sandbox, cs); }
    } else if (!strcmp(k, "sandbox_mode")) {
        if (!strcmp(low, "enforce")) set_str(&cfg->sandbox, ""); else if (!strcmp(low, "off")) set_str(&cfg->sandbox, "off"); else rc = fail_msg(err, "%s", "sandbox_mode must be enforce or off");
    } else if ((!strcmp(k, "update_channel") && !bs_cfg_in3(v, "stable", "beta", NULL)) || (!strcmp(k, "harness_mode") && !bs_cfg_in3(v, "ptc", "ptc-only", "standard"))) { rc = fail_msg(err, "invalid %s", k); }
    else if (!strcmp(k, "harness")) { const char *cn = harness_canonical_name(cfg, v); if (!cn) rc = fail_msg(err, "unknown harness %s", v); else set_str(&cfg->harness, cn); }
    else if (!strcmp(k, "reasoning_display")) {
        uint8_t rm = harness_parse_reasoning(v, false, &ok);
        if (!ok) rc = fail_msg(err, "unknown reasoning_display %s (collapsed|expanded|status|drawer|hidden)", v);
        else { set_str(&cfg->reasoning_display, harness_reasoning_name(rm)); cfg->show_thinking = strcmp(cfg->reasoning_display, "hidden") != 0; }
    } else if (!strcmp(k, "show_thinking_blocks")) {
        if (!parse_bool_strict(v, &ok)) rc = fail_msg(err, "%s", "expected bool");
        else {
            cfg->show_thinking = ok;
            if (!ok && (!cfg->reasoning_display || strcmp(cfg->reasoning_display, "hidden") != 0)) set_str(&cfg->reasoning_display, "hidden");
            else if (ok && cfg->reasoning_display && !strcmp(cfg->reasoning_display, "hidden")) set_str(&cfg->reasoning_display, "collapsed");
        }
    }
    else if (!strcmp(k, "default_selected_permission")) { if (!bs_cfg_in3(low, "allow", "deny", NULL)) rc = fail_msg(err, "%s", "must be allow or deny"); else set_str(&cfg->default_selected_permission, low); }
    else if (!strcmp(k, "vision_model")) set_str(&cfg->vision_model, (!low[0] || bs_cfg_in3(low, "none", "off", NULL)) ? NULL : v);
    else if (!strcmp(k, "remote_host")) { if (!low[0] || bs_cfg_in3(low, "none", "off", NULL)) set_str(&cfg->remote_host, NULL); else if (!peers_valid_ssh_host(v)) rc = fail_msg(err, "invalid remote_host %s", v); else set_str(&cfg->remote_host, v); }
    else if ((!strcmp(k, "max_agents") || !strcmp(k, "max_total_agents") || !strcmp(k, "max_steps")) && bs_cfg_in3(low, "off", "none", "unlimited")) *(size_t *)((char *)cfg + f->off) = 0;
    else if (!strcmp(k, "model_variant")) { if (!low[0] || bs_cfg_in3(low, "off", "none", NULL)) set_str(&cfg->model_variant, ""); else if (bs_cfg_in3(low, "nitro", "floor", "exacto")) set_str(&cfg->model_variant, low); else rc = fail_msg(err, "unknown variant %s", v); }
    else if (!strcmp(k, "fallback_models")) {
        if (!strcmp(low, "default")) { clear_str_list(&cfg->fallback_models, &cfg->n_fallback_models); cfg->has_explicit_fallback = false; }
        else if (bs_cfg_in3(low, "none", "off", "[]")) { clear_str_list(&cfg->fallback_models, &cfg->n_fallback_models); cfg->has_explicit_fallback = true; }
        else {
            cfg->has_explicit_fallback = true; parse_csv(v, &cfg->fallback_models, &cfg->n_fallback_models);
            for (size_t i = 0; i < cfg->n_fallback_models; i++) { char j[256]; const char *r = rewrite_local_alias(cfg, cfg->fallback_models[i], j); if (r != cfg->fallback_models[i]) set_str(&cfg->fallback_models[i], r); }
        }
    } else if (!strcmp(k, "openrouter_models")) parse_csv(v, &cfg->openrouter_models, &cfg->n_openrouter_models);
    else if (!strcmp(k, "subagent_model") || !strcmp(k, "subagent_effort")) {
        bool eff = !strcmp(k, "subagent_effort"); char **mm = eff ? &cfg->subagent_effort_mode : &cfg->subagent_model_mode, **mv = eff ? &cfg->subagent_effort : &cfg->subagent_model;
        if (bs_cfg_in3(v, "inherit", "same", NULL)) { set_str(mm, "inherit"); set_str(mv, NULL); } else if (!strcmp(v, "options")) set_str(mm, "options");
        else if (eff && !resolve_effort(v, eb, sizeof(eb))) rc = fail_msg(err, "unknown effort %s", v);
        else { char j[256]; set_str(mm, "fixed"); set_str(mv, eff ? eb : rewrite_local_alias(cfg, v, j)); }
    } else if (!strcmp(k, "subagent_model_options") || !strcmp(k, "subagent_effort_options")) {
        bool eff = !strcmp(k, "subagent_effort_options"); SubagentOption **op = eff ? &cfg->subagent_effort_opts : &cfg->subagent_model_opts; size_t *np = eff ? &cfg->n_subagent_effort_opts : &cfg->n_subagent_model_opts;
        if (bs_cfg_in3(low, "none", "off", "[]")) { subopts_free(*op, *np); *op = NULL; *np = 0; }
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
    else if (!strcmp(k, "fallback_models")) { clear_str_list(&cfg->fallback_models, &cfg->n_fallback_models); cfg->has_explicit_fallback = false; }
    else if (!strcmp(k, "openrouter_models")) clear_str_list(&cfg->openrouter_models, &cfg->n_openrouter_models);
    else if (!strcmp(k, "subagent_model")) { set_str(&cfg->subagent_model_mode, "inherit"); set_str(&cfg->subagent_model, NULL); }
    else if (!strcmp(k, "subagent_effort")) { set_str(&cfg->subagent_effort_mode, "inherit"); set_str(&cfg->subagent_effort, NULL); }
    else if (!strcmp(k, "subagent_model_options")) { subopts_free(cfg->subagent_model_opts, cfg->n_subagent_model_opts); cfg->subagent_model_opts = NULL; cfg->n_subagent_model_opts = 0; }
    else if (!strcmp(k, "subagent_effort_options")) { subopts_free(cfg->subagent_effort_opts, cfg->n_subagent_effort_opts); cfg->subagent_effort_opts = NULL; cfg->n_subagent_effort_opts = 0; }
    else if (!strcmp(k, "reasoning_display") || !strcmp(k, "show_thinking_blocks")) { set_str(&cfg->reasoning_display, "collapsed"); cfg->show_thinking = true; }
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
char *get_api_key(const BsConfig *cfg, const char *provider) {
    if (!provider || !*provider) return NULL;
    const ProviderConfig *pc = config_find_provider(cfg, provider); if (pc && pc->no_key) return NULL;
    char envs[8][128], tmp[1024]; size_t n_envs = 0; collect_key_envs(cfg, provider, envs, &n_envs);
    for (size_t i = 0; i < n_envs; i++) if (env_nonempty(envs[i], tmp, sizeof(tmp))) return bs_strdup(tmp);
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); const char *sv = json_str(parse_json_file(&a, p.keys_file), provider, NULL);
    char *res = NULL; if (sv) { res = bs_strdup(sv); trim_ascii(res); if (!*res) { free(res); res = NULL; } }
    arena_free(&a); return res;
}
int save_api_key(const char *provider, const char *key) {
    if (!provider || !*provider || !key) return -1; else bs_ensure_home();
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = parse_json_file(&a, p.keys_file);
    char *tk = bs_strdup(key); trim_ascii(tk); json_obj_set(&a, kj, provider, json_new_str(&a, tk)); free(tk);
    int rc = bs_cfg_write_json_file(p.keys_file, kj, 0600); arena_free(&a); return rc;
}
int remove_api_key(const char *provider, bool all) {
    if (!all && (!provider || !*provider)) return -1; else { BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = all ? json_new_obj(&a) : parse_json_file(&a, p.keys_file); if (!all) json_obj_del(kj, provider); int rc = bs_cfg_write_json_file(p.keys_file, kj, 0600); arena_free(&a); return rc; }
}
void list_stored_key_providers(Buf *out) {
    if (!out) return; else { BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 2048); Json *kj = parse_json_file(&a, p.keys_file); for (size_t i = 0; i < kj->u.obj.len; i++) if (kj->u.obj.items[i].val->kind == J_STR && kj->u.obj.items[i].val->u.str.len) buf_printf(out, "%s\n", kj->u.obj.items[i].key); arena_free(&a); }
}
