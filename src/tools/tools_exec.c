#include "bs_agent.h"
#include <arpa/inet.h>

#define WEB_FETCH_MAX (64U * 1024U)

typedef struct { const char *name, *desc, *params; } SchemaDef;

static const SchemaDef CORE_SCHEMAS[] = {
    {"read", "Read file with optional 1-based offset and limit.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}}}"},
    {"write", "Create or overwrite a file.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"content\"]}"},
    {"edit", "Replace exact text inside a file.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"old_string\":{\"type\":\"string\"},\"new_string\":{\"type\":\"string\"},\"replace_all\":{\"type\":\"boolean\"}},\"required\":[\"old_string\",\"new_string\"]}"},
    {"apply_patch", "Apply a structured patch (*** Begin Patch ... *** End Patch).", "{\"type\":\"object\",\"properties\":{\"patch\":{\"type\":\"string\"}},\"required\":[\"patch\"]}"},
    {"glob", "Find files matching a glob pattern.", "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}},\"required\":[\"pattern\"]}"},
    {"grep", "Search file contents with regex.", "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"glob\":{\"type\":\"string\"},\"case_insensitive\":{\"type\":\"boolean\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"pattern\"]}"},
    {"list_dir", "List files and directories at a path.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}"},
    {"bash", "Execute a shell command in the workspace.", "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},\"timeout_ms\":{\"type\":\"integer\"},\"working_directory\":{\"type\":\"string\"},\"background\":{\"type\":\"boolean\"}},\"required\":[\"command\"]}"},
    {"todo_write", "Replace the session task checklist.", "{\"type\":\"object\",\"properties\":{\"todos\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"priority\":{\"type\":\"string\"}},\"required\":[\"id\",\"content\",\"status\"]}}},\"required\":[\"todos\"]}"},
    {"skill", "Load a skill's SKILL.md by name, or list skills.", "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}"},
    {"screen", "Control an isolated virtual screen session (create, launch, screenshot, input, windows, close).", "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"create\",\"list\",\"launch\",\"screenshot\",\"click\",\"double_click\",\"right_click\",\"move\",\"drag\",\"scroll\",\"type\",\"key\",\"hotkey\",\"windows\",\"focus\",\"close\"]},\"screen_id\":{\"type\":\"string\"},\"width\":{\"type\":\"integer\"},\"height\":{\"type\":\"integer\"},\"idle_timeout_sec\":{\"type\":\"integer\"},\"max_lifetime_sec\":{\"type\":\"integer\"},\"command\":{\"type\":\"string\"},\"app\":{\"type\":\"string\"},\"bundle_id\":{\"type\":\"string\"},\"urls\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"only_screen_pid\":{\"type\":\"boolean\"},\"x\":{\"type\":\"number\"},\"y\":{\"type\":\"number\"},\"from_x\":{\"type\":\"number\"},\"from_y\":{\"type\":\"number\"},\"to_x\":{\"type\":\"number\"},\"to_y\":{\"type\":\"number\"},\"dx\":{\"type\":\"number\"},\"dy\":{\"type\":\"number\"},\"direction\":{\"type\":\"string\"},\"amount\":{\"type\":\"number\"},\"button\":{\"type\":\"string\"},\"element_index\":{\"type\":\"integer\"},\"element_token\":{\"type\":\"string\"},\"text\":{\"type\":\"string\"},\"key\":{\"type\":\"string\"},\"keys\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"modifiers\":{\"type\":\"array\",\"items\":{\"type\":\"string\"}},\"hotkey\":{\"type\":\"string\"},\"window_id\":{\"type\":\"integer\"},\"pid\":{\"type\":\"integer\"}},\"required\":[\"action\"]}"},
    {"user_tiles", "Inspect or control the user's real desktop tiling workspaces and windows (always requires approval).", "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"focus_workspace\",\"move_window\",\"set_layout\"]},\"workspace\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":5},\"window\":{\"type\":\"string\"},\"layout\":{\"type\":\"string\"}},\"required\":[\"action\"]}"},
    {"bg_job", "Inspect, wait on, read output from, or kill background shell jobs.", "{\"type\":\"object\",\"properties\":{\"action\":{\"type\":\"string\",\"enum\":[\"list\",\"status\",\"output\",\"wait\",\"kill\"]},\"id\":{\"type\":\"string\"},\"timeout_ms\":{\"type\":\"integer\"},\"tail_bytes\":{\"type\":\"integer\"},\"offset\":{\"type\":\"integer\"}},\"required\":[\"action\"]}"},
    {"timer", "Sleep for a bounded duration or until a background job finishes.", "{\"type\":\"object\",\"properties\":{\"seconds\":{\"type\":\"number\"},\"until_job_id\":{\"type\":\"string\"},\"note\":{\"type\":\"string\"}}}"},
    {"chat_search", "Search messages in current session (including pre-compaction history) or previous chat sessions.", "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"},\"scope\":{\"type\":\"string\",\"enum\":[\"current\",\"previous\",\"all\"]},\"session_id\":{\"type\":\"string\"},\"role\":{\"type\":\"string\",\"enum\":[\"any\",\"user\",\"assistant\",\"tool\",\"thinking\"]},\"around_index\":{\"type\":\"integer\"},\"context\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"},\"all_projects\":{\"type\":\"boolean\"}}}"}
};

static const char WEB_SEARCH_P[] = "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}";
static const char WEB_FETCH_P[] = "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}";
static const char RUN_CODE_P[] = "{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"},\"description\":{\"type\":\"string\"},\"timeout_ms\":{\"type\":\"integer\"}},\"required\":[\"code\"]}";
static const char SUBAGENT_P[] = "{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\"},\"prompt\":{\"type\":\"string\"}},\"required\":[\"task\"]}";

static void emit_schema(Buf *out, bool *first, const char *name, const char *desc, const char *params) {
    if (!*first) buf_push_c(out, ',');
    *first = false;
    buf_puts(out, "{\"type\":\"function\",\"function\":{\"name\":"); bs_jstr(out, name);
    buf_puts(out, ",\"description\":"); bs_jstr(out, desc); buf_printf(out, ",\"parameters\":%s}}", params);
}

void builtin_tool_schemas(const ToolContext *ctx, bool include_ptc, bool include_subagent, Buf *out_json_array) {
    if (!out_json_array) return;
    buf_clear(out_json_array); buf_push_c(out_json_array, '[');
    bool first = true, ptc_only = ctx && ctx->cfg && ctx->cfg->harness_mode && !strcmp(ctx->cfg->harness_mode, "ptc-only");
    if (!ptc_only) {
        for (size_t i = 0; i < sizeof(CORE_SCHEMAS) / sizeof(CORE_SCHEMAS[0]); i++)
            emit_schema(out_json_array, &first, CORE_SCHEMAS[i].name, CORE_SCHEMAS[i].desc, CORE_SCHEMAS[i].params);
        if (ctx && ctx->web_enabled) {
            emit_schema(out_json_array, &first, "web_search", "Search web via OpenRouter.", WEB_SEARCH_P);
            emit_schema(out_json_array, &first, "web_fetch", "Fetch text content from a URL.", WEB_FETCH_P);
        }
    }
    if (include_ptc || ptc_only) emit_schema(out_json_array, &first, "run_code", "Execute persistent async Python 3 (await tools.<name>(args); show output with inspect(...)).", RUN_CODE_P);
    if (!ptc_only && include_subagent) emit_schema(out_json_array, &first, "subagent", "Delegate a self-contained task to a subagent.", SUBAGENT_P);
    buf_push_c(out_json_array, ']');
}

static const char *py_param_type(const Json *prop) {
    const char *t = json_str(prop, "type", "");
    return !strcmp(t, "string") ? "str" : !strcmp(t, "integer") ? "int" : !strcmp(t, "number") ? "float"
         : !strcmp(t, "boolean") ? "bool" : !strcmp(t, "array") ? "list" : !strcmp(t, "object") ? "dict" : "Any";
}
static bool is_req_param(const Json *req, const char *key) {
    for (size_t i = 0; req && req->kind == J_ARR && key && i < req->u.arr.len; i++)
        if (req->u.arr.items[i]->kind == J_STR && !strcmp(req->u.arr.items[i]->u.str.s, key)) return true;
    return false;
}
static bool is_py_ident(const char *s) {
    if (!s || (!isalpha((unsigned char)s[0]) && s[0] != '_')) return false;
    for (size_t i = 1; s[i]; i++) if (!isalnum((unsigned char)s[i]) && s[i] != '_') return false;
    return true;
}
static void emit_ptc_sdk_sig(Buf *out, const char *name, const char *params_json) {
    Arena a; arena_init(&a, 2048); bool ident = is_py_ident(name), first = true;
    Json *p = (params_json && params_json[0]) ? json_parse(&a, params_json, strlen(params_json), NULL, 0) : NULL;
    Json *props = json_get(p, "properties"), *req = json_get(p, "required");
    if (ident) buf_printf(out, "async def %s(", name); else { buf_puts(out, "# await tools["); bs_jstr(out, name); buf_puts(out, "]("); }
    for (int pass = 0; props && props->kind == J_OBJ && pass < 2; pass++)
        for (size_t i = 0; i < props->u.obj.len; i++) {
            const JsonKV *kv = &props->u.obj.items[i]; bool rq = is_req_param(req, kv->key);
            if ((pass == 0) == rq) { buf_printf(out, "%s%s: %s%s", first ? "" : ", ", kv->key, py_param_type(kv->val), rq ? "" : " = None"); first = false; }
        }
    buf_puts(out, ident ? ") -> str" : ")");
    Json *act = json_get(json_get(props, "action"), "enum");
    if (act && act->kind == J_ARR && act->u.arr.len > 0) {
        buf_puts(out, "  # action: "); bool af = true;
        for (size_t i = 0; i < act->u.arr.len; i++) if (act->u.arr.items[i]->kind == J_STR) { buf_printf(out, "%s%s", af ? "" : "|", act->u.arr.items[i]->u.str.s); af = false; }
    } else if (!strcmp(name, "read")) buf_puts(out, "  # alias: file_path; returns line-numbered text");
    buf_push_c(out, '\n'); arena_free(&a);
}
void builtin_tool_ptc_sdk(const ToolContext *ctx, bool include_subagent, bool (*allow_fn)(const void *, const char *), const void *allow_ctx, Buf *out) {
    if (!out) return;
    buf_puts(out, "\nTool calling (PTC-only): only `run_code` is exposed as a tool. State persists across calls (top-level vars/imports stay alive; show values with `inspect(...)`). Call tools inside async Python 3 with `await tools.<name>(...)`:\n```python\n");
    for (size_t i = 0; i < sizeof(CORE_SCHEMAS) / sizeof(CORE_SCHEMAS[0]); i++) if (!allow_fn || allow_fn(allow_ctx, CORE_SCHEMAS[i].name)) emit_ptc_sdk_sig(out, CORE_SCHEMAS[i].name, CORE_SCHEMAS[i].params);
    if (ctx && ctx->web_enabled) { if (!allow_fn || allow_fn(allow_ctx, "web_search")) emit_ptc_sdk_sig(out, "web_search", WEB_SEARCH_P); if (!allow_fn || allow_fn(allow_ctx, "web_fetch")) emit_ptc_sdk_sig(out, "web_fetch", WEB_FETCH_P); }
    if (include_subagent && (!allow_fn || allow_fn(allow_ctx, "subagent"))) emit_ptc_sdk_sig(out, "subagent", SUBAGENT_P);
    for (size_t i = 0; ctx && i < ctx->n_mcp_tools; i++) if (!allow_fn || allow_fn(allow_ctx, ctx->mcp_tools[i].name)) emit_ptc_sdk_sig(out, ctx->mcp_tools[i].name, ctx->mcp_tools[i].schema_json);
    buf_puts(out, "```\n");
}

int tools_resolve_and_check(const ToolContext *ctx, const char *raw, char *abs_out, size_t cap, Buf *out) {
    const char *base = ctx->cwd[0] ? ctx->cwd : ".";
    if (!raw || !raw[0]) normalize_lexical_path(base, abs_out, cap);
    else if (raw[0] == '/') normalize_lexical_path(raw, abs_out, cap);
    else {
        char j[PATH_MAX * 2];
        snprintf(j, sizeof(j), "%s/%s", base, raw);
        normalize_lexical_path(j, abs_out, cap);
    }
    if (hidden_paths_match(&ctx->hidden, abs_out)) { if (out) buf_printf(out, "access denied: %s is protected", abs_out); return -1; }
    return 0;
}

const char *tools_rel_or_abs(const ToolContext *ctx, const char *abs_p) {
    size_t clen = strlen(ctx->cwd);
    return (clen > 0 && !strncmp(abs_p, ctx->cwd, clen) && abs_p[clen] == '/') ? abs_p + clen + 1 : abs_p;
}

int tools_check_deny(const ToolContext *ctx, const char *tool, const char *arg, Buf *out) {
    if (!ctx->cfg || !ctx->cfg->n_deny_rules) return 0;
    char norm[PATH_MAX], rp[PATH_MAX], j[PATH_MAX * 2];
    bool is_fs = strcmp(tool, "bash") && strcmp(tool, "run_code") && strncmp(tool, "web_", 4) && strcmp(tool, "chat_search");
    const char *chk = arg;
    if (is_fs && arg && arg[0]) {
        if (arg[0] == '/') normalize_lexical_path(arg, norm, sizeof(norm));
        else { snprintf(j, sizeof(j), "%s/%s", ctx->cwd[0] ? ctx->cwd : ".", arg); normalize_lexical_path(j, norm, sizeof(norm)); }
        chk = norm;
    }
    if (match_rule_list(ctx->cfg->deny_rules, ctx->cfg->n_deny_rules, tool, arg, ctx->cwd) ||
        (chk != arg && match_rule_list(ctx->cfg->deny_rules, ctx->cfg->n_deny_rules, tool, chk, ctx->cwd)) ||
        (is_fs && chk && realpath(chk, rp) && strcmp(rp, chk) && match_rule_list(ctx->cfg->deny_rules, ctx->cfg->n_deny_rules, tool, rp, ctx->cwd))) {
        buf_printf(out, "blocked by deny rule for %s", tool); return -1;
    }
    return 0;
}

int tools_authorize(ToolContext *ctx, const char *tool, const char *arg, const char *summary,
                    const char *detail, bool is_net, bool is_edit, bool is_esc,
                    bool force_approval, Buf *out, bool *out_declined) {
    if (tools_check_deny(ctx, tool, arg, out) != 0) return -1;
    if (is_edit && (ctx->mode == MODE_PLAN || ctx->sandbox == SANDBOX_READ_ONLY)) { buf_puts(out, "rejected: read-only/plan mode forbids edits"); return -1; }
    if (!strcmp(tool, "bash") && ctx->mode == MODE_PLAN) { buf_puts(out, "rejected: plan mode forbids bash"); return -1; }
    if (!force_approval && ((ctx->cfg && match_allow_rule_list(ctx->cfg->allow_rules, ctx->cfg->n_allow_rules, tool, arg, ctx->cwd)) ||
         match_allow_rule_list(ctx->session_allows, ctx->n_session_allows, tool, arg, ctx->cwd))) return 0;
    if (ctx->mode == MODE_PLAN || ctx->mode == MODE_DONT_ASK) { buf_printf(out, "declined by %s mode", mode_id_name(ctx->mode)); if (out_declined) *out_declined = true; return -1; }
    if (!((ctx->mode == MODE_ASK) || (ctx->mode == MODE_AUTO && (is_net || is_esc)))) return 0;
    if (!ctx->approve_cb) { buf_puts(out, "approval required in non-interactive mode"); if (out_declined) *out_declined = true; return -1; }
    ApprovalRequest req = { tool, summary ? summary : tool, detail ? detail : "", is_net, is_esc };
    ApprovalDecision d = ctx->approve_cb(&req, ctx->approve_ctx);
    if (d == APPROVE_ONCE) return 0;
    if (d == APPROVE_ALWAYS) {
        char rbuf[256]; const char *rule = tool;
        if (!strcmp(tool, "bash") && arg) {
            while (isspace((unsigned char)*arg)) arg++;
            size_t n = 0; while (arg[n] && !isspace((unsigned char)arg[n]) && n < 120) n++;
            const char *sl = memchr(arg, '/', n), *bn = arg; size_t bl = n;
            while (sl) { bn = sl + 1; bl = (size_t)((arg + n) - bn); sl = memchr(bn, '/', bl); }
            char btmp[128]; snprintf(btmp, sizeof(btmp), "%.*s", (int)(bl < 127 ? bl : 127), bn);
            bool bad = !n || strpbrk(arg, "*?[]") != NULL || guard_in_words(btmp, "env sh bash zsh dash ksh fish sudo doas pkexec xargs find eval exec python python3 node perl ruby lua php pwsh");
            if (bad) { if (strpbrk(arg, "*?[]")) return 0; snprintf(rbuf, sizeof(rbuf), "Bash(%.*s)", (int)bs_utf8_trunc_len(arg, 240), arg); }
            else snprintf(rbuf, sizeof(rbuf), "Bash(%.*s:*)", (int)n, arg);
            rule = rbuf;
        }
        ctx->session_allows = (char **)realloc(ctx->session_allows, (ctx->n_session_allows + 1) * sizeof(char *));
        if (!ctx->session_allows) abort();
        ctx->session_allows[ctx->n_session_allows++] = bs_strdup(rule);
        return 0;
    }
    if (out_declined) *out_declined = true;
    buf_puts(out, "declined by user");
    return -1;
}

static int tool_bash(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *cmd = json_str(args, "command", NULL), *wdir = json_str(args, "working_directory", NULL);
    if (!cmd || !cmd[0]) { buf_puts(out, "bash requires command"); return -1; }
    if (ctx->mode == MODE_PLAN) { buf_puts(out, "rejected: plan mode forbids bash"); return -1; }
    bool bg_req = json_bool(args, "background", false);
    int64_t tmo = json_i64(args, "timeout_ms", 120000);
    if (tmo < 100) tmo = 100; else if (tmo > 3600000) tmo = 3600000;
    char run_cwd[PATH_MAX];
    if (tools_resolve_and_check(ctx, (wdir && wdir[0]) ? wdir : NULL, run_cwd, sizeof(run_cwd), out) != 0) return -1;
    ShellAnalysis sa; shell_analyze(cmd, &sa);
    bool net_blk = sa.needs_network && !ctx->allow_net;
    if (net_blk && ctx->sandbox == SANDBOX_READ_ONLY) { buf_puts(out, "strict sandbox blocks network commands"); return -1; }
    if (tools_authorize(ctx, "bash", cmd, cmd, sa.reason, net_blk, false,
                        sa.needs_approval || net_blk, sa.is_destructive || net_blk, out, out_declined) != 0) return -1;
    bool eff_net = ctx->allow_net && ctx->sandbox != SANDBOX_READ_ONLY;
    if (bg_req) {
        if (!ctx->bg_jobs) ctx->bg_jobs = bg_jobs_new();
        if (!ctx->bg_jobs) { buf_puts(out, "failed to initialize background job table"); return -1; }
        char bg_id[32] = ""; Buf err_out; buf_init(&err_out);
        if (bg_spawn_cmd(ctx->bg_jobs, cmd, run_cwd, ctx->sandbox, eff_net, &ctx->hidden, bg_id, sizeof(bg_id), &err_out) != 0) {
            if (err_out.len) buf_push(out, err_out.data, err_out.len); else buf_puts(out, "failed to spawn background command");
            buf_free(&err_out); return -1;
        }
        buf_free(&err_out); buf_printf(out, "{\"background\":true,\"id\":\"%s\"}", bg_id);
        return 0;
    }
    if (!ctx->bg_jobs && ctx->bg_flag) ctx->bg_jobs = bg_jobs_new();
    Buf cmd_out; buf_init(&cmd_out); int ec = 0; bool backgrounded = false; char bg_id[32] = "";
    int rc = run_sandboxed_cmd_bg(cmd, run_cwd, ctx->sandbox, eff_net, &ctx->hidden, (int)tmo,
                                  ctx->cancel_flag, ctx->bg_flag, ctx->bg_jobs, &backgrounded, bg_id, sizeof(bg_id), &cmd_out, &ec);
    if (rc != 0) { if (cmd_out.len) buf_push(out, cmd_out.data, cmd_out.len); else buf_puts(out, "[bash failed to execute command]"); buf_free(&cmd_out); return -1; }
    if (backgrounded) {
        if (cmd_out.len) { buf_push(out, cmd_out.data, cmd_out.len); if (cmd_out.data[cmd_out.len - 1] != '\n') buf_push_c(out, '\n'); }
        buf_printf(out, "[moved to background as %s; inspect via bg_job or timer]", bg_id);
        buf_free(&cmd_out); return 0;
    }
    if (ec != 0) buf_printf(out, "[exit %d]\n", ec);
    if (cmd_out.len) buf_push(out, cmd_out.data, cmd_out.len);
    buf_free(&cmd_out);
    return 0;
}

static char *parse_fm_field(const char *md, const char *key) {
    if (!md || strncmp(md, "---", 3)) return NULL;
    const char *p = md + 3; while (*p == '\r' || *p == '\n') p++;
    const char *end = strstr(p, "\n---"); if (!end) return NULL;
    for (size_t kl = strlen(key); p < end; ) {
        const char *nl = strchr(p, '\n'), *lend = (nl && nl < end) ? nl : end;
        if ((size_t)(lend - p) > kl + 1 && !strncmp(p, key, kl) && p[kl] == ':') {
            const char *v = p + kl + 1, *ve = lend;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) ve--;
            if (ve - v >= 2 && ((v[0] == '\'' && ve[-1] == '\'') || (v[0] == '"' && ve[-1] == '"'))) { v++; ve--; }
            char *res = (char *)malloc((size_t)(ve - v) + 1); if (!res) abort();
            memcpy(res, v, (size_t)(ve - v)); res[ve - v] = '\0'; return res;
        }
        p = nl ? nl + 1 : end;
    }
    return NULL;
}

static void scan_skills_dir(const char *dir, SkillInfo **arr, size_t *n, size_t *cap) {
    DIR *dp = opendir(dir); if (!dp) return;
    for (struct dirent *ent; (ent = readdir(dp)) != NULL; ) {
        if (ent->d_name[0] == '.') continue;
        char sub[PATH_MAX], sm[PATH_MAX]; struct stat st;
        if (!bs_path_join2(sub, sizeof(sub), dir, ent->d_name) || !bs_path_join2(sm, sizeof(sm), sub, "SKILL.md") ||
            stat(sm, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        Buf b; buf_init(&b); if (read_file_buf(sm, 65536, &b) != 0) { buf_free(&b); continue; }
        char *name = parse_fm_field(b.data, "name");
        if (!name || !name[0]) { free(name); name = bs_strdup(ent->d_name); }
        bool dup = false;
        for (size_t i = 0; i < *n; i++) if (!strcmp((*arr)[i].name, name)) { dup = true; break; }
        if (!dup) {
            char *desc = parse_fm_field(b.data, "description");
            if (*n >= *cap) { *cap = *cap ? *cap * 2 : 16; if (!(*arr = (SkillInfo *)realloc(*arr, *cap * sizeof(SkillInfo)))) abort(); }
            (*arr)[(*n)++] = (SkillInfo){ name, desc ? desc : bs_strdup(""), bs_strdup(sm) };
        } else free(name);
        buf_free(&b);
    }
    closedir(dp);
}

static int cmp_skill_info(const void *a, const void *b) {
    const SkillInfo *sa = (const SkillInfo *)a, *sb = (const SkillInfo *)b;
    return strcmp(sa->name ? sa->name : "", sb->name ? sb->name : "");
}

int discover_skills(const char *cwd, bool include_agents_skills, SkillInfo **out, size_t *out_n) {
    if (!out || !out_n) return -1;
    *out = NULL; *out_n = 0; size_t cap = 0;
    BsPaths bp; bs_paths_get(&bp);
    char d[PATH_MAX]; const char *c = (cwd && cwd[0]) ? cwd : ".";
    if (bs_path_join2(d, sizeof(d), c, ".bs/skills")) scan_skills_dir(d, out, out_n, &cap);
    if (include_agents_skills && bs_path_join2(d, sizeof(d), c, ".agents/skills")) scan_skills_dir(d, out, out_n, &cap);
    if (bs_path_join2(d, sizeof(d), bp.bs_home, "skills")) scan_skills_dir(d, out, out_n, &cap);
    if (include_agents_skills && bs_path_join2(d, sizeof(d), bp.home, ".agents/skills")) scan_skills_dir(d, out, out_n, &cap);
    bool has_local = false;
    for (size_t i = 0; i < *out_n; i++) if (!strcmp((*out)[i].name, "bs-local")) has_local = true;
    if (!has_local) {
        *out = (SkillInfo *)realloc(*out, (*out_n + 1) * sizeof(SkillInfo));
        if (!*out) abort();
        (*out)[(*out_n)++] = (SkillInfo){ bs_strdup("bs-local"),
            bs_strdup("Configure local LLM servers with BS (providers, max_agents, prefix/KV cache, compaction)."), NULL };
    }
    if (*out_n > 1) qsort(*out, *out_n, sizeof(SkillInfo), cmp_skill_info);
    return 0;
}

void free_skills(SkillInfo *s, size_t n) {
    if (!s) return;
    for (size_t i = 0; i < n; i++) { free(s[i].name); free(s[i].description); free(s[i].path); }
    free(s);
}

static int tool_skill(ToolContext *ctx, const Json *args, Buf *out) {
    SkillInfo *sk = NULL; size_t n = 0;
    discover_skills(ctx->cwd, ctx->cfg && ctx->cfg->agents_skills, &sk, &n);
    const char *q = json_str(args, "name", NULL);
    int rc = 0;
    if (q && q[0]) {
        bool found = false;
        for (size_t i = 0; i < n; i++) if (!strcmp(sk[i].name, q)) {
            found = true;
            if (sk[i].path && read_file_buf(sk[i].path, 256U * 1024U, out) != 0) {
                buf_printf(out, "read %s failed", sk[i].path); rc = -1;
            } else if (!sk[i].path) {
                buf_printf(out, "# %s\n\n%s\n", sk[i].name, sk[i].description);
            }
            break;
        }
        if (!found) { buf_printf(out, "unknown skill %s", q); rc = -1; }
    } else {
        for (size_t i = 0; i < n; i++) {
            if (i) buf_push_c(out, '\n');
            buf_printf(out, "%s: %s", sk[i].name, sk[i].description);
        }
    }
    free_skills(sk, n);
    return rc;
}

static void web_report_http_err(const char *tool, const char *target, int rc, const HttpResponse *resp, Buf *out) {
    if (rc != 0) buf_printf(out, "%s transport error%s%s (connection/TLS failed or timed out)", tool, target ? " for " : "", target ? target : "");
    else { size_t sn = (resp->body.data && resp->body.len) ? bs_utf8_trunc_len(resp->body.data, 300) : 0;
        if (sn) buf_printf(out, "%s HTTP %d: %.*s", tool, resp->status, (int)sn, resp->body.data); else buf_printf(out, "%s HTTP %d", tool, resp->status); }
}

static int tool_web_search(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    if (!ctx->web_enabled) { buf_puts(out, "web_search is disabled"); return -1; }
    const char *q = json_str(args, "query", NULL);
    if (!q || !q[0]) { buf_puts(out, "web_search requires query"); return -1; }
    if (tools_authorize(ctx, "web_search", q, q, "web_search", true, false, false, false, out, out_declined) != 0) return -1;
    char *key = get_api_key(ctx->cfg, "openrouter");
    if (!key || !key[0]) { free(key); buf_puts(out, "openrouter key missing"); return -1; }
    const char *wm = (ctx->cfg && ctx->cfg->web_model && ctx->cfg->web_model[0]) ? ctx->cfg->web_model : BS_DEFAULT_MODEL;
    char model[256]; size_t wl = strlen(wm);
    snprintf(model, sizeof(model), (wl >= 7 && !strcmp(wm + wl - 7, ":online")) ? "%s" : "%s:online", wm);
    Buf body; buf_init(&body);
    buf_puts(&body, "{\"model\":"); bs_jstr(&body, model);
    buf_puts(&body, ",\"messages\":[{\"role\":\"user\",\"content\":"); bs_jstr(&body, q); buf_puts(&body, "}]}");
    char auth[1024]; snprintf(auth, sizeof(auth), "Bearer %s", key); free(key);
    HttpHeader hdrs[2] = { { "Authorization", auth }, { "Content-Type", "application/json" } };
    HttpResponse resp;
    int rc = http_request("POST", BS_OPENROUTER_BASE "/chat/completions", hdrs, 2, body.data, body.len, NULL, 30000, &resp);
    buf_free(&body);
    if (rc != 0 || resp.status < 200 || resp.status >= 300) {
        web_report_http_err("web_search", NULL, rc, &resp, out); http_response_free(&resp); return -1;
    }
    Arena a; arena_init(&a, 8192);
    Json *root = json_parse(&a, resp.body.data ? resp.body.data : "", resp.body.len, NULL, 0);
    Json *ch = json_get(root, "choices");
    const char *ans = (ch && ch->kind == J_ARR && ch->u.arr.len)
                    ? json_str(json_get(ch->u.arr.items[0], "message"), "content", NULL) : NULL;
    buf_puts(out, ans ? ans : "(no answer)");
    arena_free(&a); http_response_free(&resp);
    return 0;
}

static bool is_blocked_fetch_url(const char *u) {
    const char *p = !strncasecmp(u, "https://", 8) ? u + 8 : !strncasecmp(u, "http://", 7) ? u + 7 : NULL;
    if (!p) return true;
    const char *ae = p + strcspn(p, "/?#"), *at = memchr(p, '@', (size_t)(ae - p)), *hs = at ? at + 1 : p;
    char h[256]; size_t hl = 0;
    if (*hs == '[') { const char *rb = memchr(hs + 1, ']', (size_t)(ae - hs - 1)); if (!rb) return true; hl = (size_t)(rb - hs - 1); hs++; }
    else { const char *co = memchr(hs, ':', (size_t)(ae - hs)); hl = co ? (size_t)(co - hs) : (size_t)(ae - hs); }
    if (!hl || hl >= sizeof(h)) return true;
    memcpy(h, hs, hl); h[hl] = '\0';
    if (!strcasecmp(h, "localhost") || (hl > 10 && !strcasecmp(h + hl - 10, ".localhost"))) return true;
    struct in_addr v4; struct in6_addr v6;
    if (inet_pton(AF_INET, h, &v4) == 1) { uint32_t x = ntohl(v4.s_addr); return (x >> 24) == 0 || (x >> 24) == 10 || (x >> 24) == 127 || (x >> 16) == 0xA9FEU || (x >> 20) == 0xAC1U || (x >> 16) == 0xC0A8U; }
    if (inet_pton(AF_INET6, h, &v6) == 1) {
        static const uint8_t lo[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}, z[16] = {0};
        return !memcmp(v6.s6_addr, lo, 16) || !memcmp(v6.s6_addr, z, 16) || (v6.s6_addr[0] & 0xFE) == 0xFC || (v6.s6_addr[0] == 0xFE && (v6.s6_addr[1] & 0xC0) == 0x80) || (!memcmp(v6.s6_addr, z, 10) && v6.s6_addr[10] == 0xFF && v6.s6_addr[11] == 0xFF);
    }
    return false;
}
static int tool_web_fetch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    if (!ctx->web_enabled) { buf_puts(out, "web_fetch is disabled"); return -1; }
    const char *u = json_str(args, "url", NULL);
    if (!u || !u[0]) { buf_puts(out, "web_fetch requires url"); return -1; }
    bool exp_ok = (ctx->cfg && match_allow_rule_list(ctx->cfg->allow_rules, ctx->cfg->n_allow_rules, "web_fetch", u, ctx->cwd)) ||
                  match_allow_rule_list(ctx->session_allows, ctx->n_session_allows, "web_fetch", u, ctx->cwd);
    if (is_blocked_fetch_url(u) && !exp_ok) { buf_puts(out, "web_fetch blocked private/loopback/metadata URL"); return -1; }
    if (tools_authorize(ctx, "web_fetch", u, u, "web_fetch", true, false, false, false, out, out_declined) != 0) return -1;
    HttpResponse resp;
    int rc = http_request("GET", u, NULL, 0, NULL, 0, NULL, 15000, &resp);
    if (rc != 0 || resp.status < 200 || resp.status >= 300) {
        web_report_http_err("web_fetch", u, rc, &resp, out); http_response_free(&resp); return -1;
    }
    const char *raw = resp.body.data ? resp.body.data : ""; bool trunc = false;
    if (resp.content_type && strcasestr(resp.content_type, "html")) {
        bool in_tag = false, skip = false, ws = true;
        for (size_t i = 0; i < resp.body.len; i++) {
            char c = raw[i];
            if (!in_tag && c == '<') {
                in_tag = true;
                if (i + 7 <= resp.body.len && (!strncasecmp(raw + i, "<script", 7) || !strncasecmp(raw + i, "<style", 6))) skip = true;
                else if (i + 8 <= resp.body.len && (!strncasecmp(raw + i, "</script", 8) || !strncasecmp(raw + i, "</style", 7))) skip = false;
            } else if (in_tag) { if (c == '>') in_tag = false; }
            else if (!skip) {
                if (isspace((unsigned char)c)) { if (!ws) { if (out->len >= WEB_FETCH_MAX) { trunc = true; break; } buf_push_c(out, c == '\n' ? '\n' : ' '); ws = true; } }
                else { if (out->len >= WEB_FETCH_MAX) { trunc = true; break; } buf_push_c(out, c); ws = false; }
            }
        }
        if (trunc && out->data) { out->len = bs_utf8_trunc_len(out->data, out->len); out->data[out->len] = '\0'; }
    } else if (resp.body.len) {
        trunc = resp.body.len > WEB_FETCH_MAX;
        buf_push(out, raw, trunc ? bs_utf8_trunc_len(raw, WEB_FETCH_MAX) : resp.body.len);
    }
    if (trunc) buf_puts(out, "\n... [truncated at 64 KB]");
    http_response_free(&resp); return 0;
}

static int tool_screen(ToolContext *ctx, const Json *args, const char *args_json, Buf *out, bool *out_declined) {
    const char *action = json_str(args, "action", "");
    if (!action[0]) { buf_puts(out, "screen requires action"); return -1; }
#ifdef __APPLE__
    bool is_ro = (!strcmp(action, "list") || !strcmp(action, "windows"));
#else
    bool is_ro = (!strcmp(action, "list") || !strcmp(action, "windows") || !strcmp(action, "screenshot"));
#endif
    if (ctx->mode == MODE_PLAN && !is_ro) { buf_puts(out, "rejected: plan mode forbids mutating screen"); return -1; }
    if (is_ro ? tools_check_deny(ctx, "screen", action, out) : tools_authorize(ctx, "screen", action, action, "virtual screen action", false, false, false, false, out, out_declined)) return -1;
    if (!ctx->screen_mgr && !(ctx->screen_mgr = screen_mgr_new())) { buf_puts(out, "failed to initialize screen manager"); return -1; }
    return screen_tool_exec(ctx->screen_mgr, args_json, ctx->cwd, out, ctx->last_screenshot, sizeof(ctx->last_screenshot));
}
static int tool_user_tiles(ToolContext *ctx, const Json *args, const char *args_json, Buf *out, bool *out_declined) {
    const char *action = json_str(args, "action", "");
    if (tools_authorize(ctx, "user_tiles", action, action[0] ? action : "user_tiles", "controls desktop tiling workspaces and windows", false, false, true, true, out, out_declined) != 0) return -1;
    return user_tiles_tool_exec(args_json, out);
}
static int tool_bg_job(ToolContext *ctx, const Json *args, const char *args_json, Buf *out) {
    if (tools_check_deny(ctx, "bg_job", json_str(args, "action", ""), out) != 0) return -1;
    if (!ctx->bg_jobs && !(ctx->bg_jobs = bg_jobs_new())) { buf_puts(out, "failed to initialize background job table"); return -1; }
    return bg_job_tool_exec_ex(ctx->bg_jobs, args_json, ctx->cancel_flag, ctx->bg_flag, ctx->sub_wake_cb, ctx->sub_wake_ctx, out);
}
static int tool_timer(ToolContext *ctx, const char *args_json, Buf *out) {
    if (tools_check_deny(ctx, "timer", "", out) != 0) return -1;
    if (!ctx->bg_jobs) ctx->bg_jobs = bg_jobs_new();
    return timer_tool_exec_ex(ctx->bg_jobs, args_json, ctx->cancel_flag, ctx->bg_flag, ctx->sub_wake_cb, ctx->sub_wake_ctx, out);
}
static int tools_chat_search(ToolContext *ctx, const Json *args, Buf *out) {
    const char *query = json_str(args, "query", NULL);
    if (tools_check_deny(ctx, "chat_search", query ? query : "", out) != 0) return -1;
    int64_t around = json_i64(args, "around_index", -1), context_n = json_i64(args, "context", 0), limit_n = json_i64(args, "limit", 0);
    return session_search_messages(ctx->cwd, ctx->session_file, ctx->session_id, ctx->history, ctx->n_history, query,
                                   json_str(args, "scope", NULL), json_str(args, "session_id", NULL), json_str(args, "role", NULL),
                                   around, context_n > 0 ? (size_t)context_n : 0, limit_n > 0 ? (size_t)limit_n : 0, json_bool(args, "all_projects", false), out);
}

int run_builtin_tool(ToolContext *ctx, const char *name, const char *args_json, Buf *out, bool *out_declined) {
    if (out_declined) *out_declined = false;
    if (!ctx || !name || !out) return -1;
    buf_clear(out);
    const char *norm = (!strcmp(name, "str_replace") || !strcmp(name, "str_replace_editor")) ? "edit"
                     : (!strcmp(name, "shell") || !strcmp(name, "run_command")) ? "bash"
                     : !strcmp(name, "ls") ? "list_dir" : name;
    Arena a; arena_init(&a, 8192); char jerr[128] = { 0 };
    const char *js = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(&a, js, strlen(js), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) { buf_printf(out, "invalid JSON: %s", jerr[0] ? jerr : "object expected"); arena_free(&a); return -1; }
    int rc = -1;
    if (!strcmp(norm, "read")) rc = tools_read(ctx, args, out);
    else if (!strcmp(norm, "write")) rc = tools_write(ctx, args, out, out_declined);
    else if (!strcmp(norm, "edit")) rc = tools_edit(ctx, args, out, out_declined);
    else if (!strcmp(norm, "apply_patch")) rc = tools_apply_patch(ctx, args, out, out_declined);
    else if (!strcmp(norm, "glob")) rc = tools_glob(ctx, args, out);
    else if (!strcmp(norm, "grep")) rc = tools_grep(ctx, args, out);
    else if (!strcmp(norm, "list_dir")) rc = tools_list_dir(ctx, args, out);
    else if (!strcmp(norm, "bash")) rc = tool_bash(ctx, args, out, out_declined);
    else if (!strcmp(norm, "todo_write")) {
        Json *todos = json_get(args, "todos");
        if (!todos || todos->kind != J_ARR) buf_puts(out, "todo_write requires todos array");
        else { Buf s; buf_init(&s); json_write(&s, todos); free(ctx->todos_json); ctx->todos_json = buf_take(&s, NULL); buf_printf(out, "updated %zu todo item(s)", todos->u.arr.len); rc = 0; }
    } else if (!strcmp(norm, "skill")) rc = tool_skill(ctx, args, out);
    else if (!strcmp(norm, "web_search")) rc = tool_web_search(ctx, args, out, out_declined);
    else if (!strcmp(norm, "web_fetch")) rc = tool_web_fetch(ctx, args, out, out_declined);
    else if (!strcmp(norm, "run_code")) rc = tools_run_code(ctx, args, out);
    else if (!strcmp(norm, "screen")) rc = tool_screen(ctx, args, js, out, out_declined);
    else if (!strcmp(norm, "user_tiles")) rc = tool_user_tiles(ctx, args, js, out, out_declined);
    else if (!strcmp(norm, "bg_job")) rc = tool_bg_job(ctx, args, js, out);
    else if (!strcmp(norm, "timer")) rc = tool_timer(ctx, js, out);
    else if (!strcmp(norm, "chat_search")) rc = tools_chat_search(ctx, args, out);
    else buf_printf(out, "unknown tool %s", norm);
    arena_free(&a); return rc;
}
