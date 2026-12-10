#include "bs_agent.h"

const char *tui_canonical_cmd(const char *raw) {
    if (!raw) return "";
    static const struct { const char *a, *c; } ALIAS[] = {
        {"/?","/help"},{"/m","/model"},{"-m","/model"},{"/models","/model"},{"/clear","/new"},{"/home","/new"},{"/welcome","/new"},{"/fork","/new"},
        {"/exit","/quit"},{"/q","/quit"},{"/config","/settings"},{"/prefs","/settings"},{"/preferences","/settings"},{"/keys","/settings"},{"/cost","/usage"},
        {"/title","/rename"},{"/summarize","/recap"},{"/memory","/recap"},{"/remember","/recap"},{"/changelog","/release-notes"},{"/credits","/about"},
        {"/providers","/provider"},{"/img","/image"},{"/pdf","/image"},{"/attach","/image"},{"/yolo","/always-approve"},{"/default","/ask"},{"/normal","/ask"},
        {"/dontask","/dont-ask"},{"/mcp","/mcps"},{"/info","/session-info"},{"/status","/session-info"},{"/log","/transcript"},{"/howto","/docs"},{"/guides","/docs"},
        {"/tour","/tutorial"},{"/onboarding","/tutorial"},{"/show-plan","/view-plan"},{"/plan-view","/view-plan"},{"/terminal-setup","/doctor"},
        {"/terminal-check","/doctor"},{"/terminal-info","/doctor"},{"/hooks","/doctor"},{"/fallbacks","/fallback"},{"/subagent","/subagents"},
        {"/subagent-model","/subagents"},{"/subeffort","/subagent-effort"},{"/maxagents","/max-agents"},{"/concurrency","/max-agents"},
        {"/parallel","/max-agents"},{"/parallel-agents","/max-agents"},{"/agents-dashboard","/dashboard"},{"/sessions","/dashboard"},
        {"/keys-help","/shortcuts"},{"/keybindings","/shortcuts"},{"/undo","/rewind"},{"/plugins","/skills"},{"/marketplace","/skills"},
        {"/jobs","/bg"},{"/bg-jobs","/bg"},
    };
    for (size_t i = 0; i < sizeof(ALIAS) / sizeof(ALIAS[0]); i++) if (!strcmp(raw, ALIAS[i].a)) return ALIAS[i].c;
    return raw;
}

bool tui_cmd_has_opts(const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < TUI_N_COMMANDS; i++) if (!strcmp(TUI_COMMANDS[i].name, name)) return TUI_COMMANDS[i].has_opts;
    return false;
}

bool tui_strip_flag(char *arg, const char *flag) {
    char *p = strstr(arg, flag);
    if (!p) return false;
    size_t fl = strlen(flag);
    if ((p == arg || isspace((unsigned char)p[-1])) && (!p[fl] || isspace((unsigned char)p[fl]))) {
        memmove(p, p + fl, strlen(p + fl) + 1); trim_ascii(arg); return true;
    }
    return false;
}

bool tui_tokens_match(const char *h1, const char *h2, const char *h3, const char *query) {
    if (!query || !*query) return true;
    char *copy = bs_strdup(query); bool ok = true;
    for (char *p = copy; *p; ) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *tok = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
        if (!((h1 && strcasestr(h1, tok)) || (h2 && strcasestr(h2, tok)) || (h3 && strcasestr(h3, tok)))) { ok = false; break; }
    }
    free(copy); return ok;
}

void tui_resolve_subagent_target(const AgentSession *s, char *op, size_t pc, char *om, size_t mc) {
    if (s->cfg.subagent_model_mode && !strcmp(s->cfg.subagent_model_mode, "fixed") && s->cfg.subagent_model && *s->cfg.subagent_model) {
        if (!resolve_localhost_model_alias(&s->cfg, s->cfg.subagent_model, op, pc, om, mc))
            split_model_target(s->cfg.subagent_model, s->provider, op, pc, om, mc);
    } else { snprintf(op, pc, "%s", s->provider); snprintf(om, mc, "%s", s->model); }
}

static void sync_session_cfg(TuiState *t, bool su, bool sp) {
    AgentSession *s = t->s; bool ok = false, strict = false;
    char prev_prov[64]; snprintf(prev_prov, sizeof(prev_prov), "%s", s->provider);
    split_model_target(s->cfg.model, s->cfg.provider, s->provider, sizeof(s->provider), s->model, sizeof(s->model));
    snprintf(s->effort, sizeof(s->effort), "%s", s->cfg.effort ? s->cfg.effort : "");
    snprintf(s->variant, sizeof(s->variant), "%s", s->cfg.model_variant ? s->cfg.model_variant : "");
    s->tctx.mode = parse_mode_id(s->cfg.mode, &ok);
    s->tctx.sandbox = resolve_sandbox_preset(s->cfg.sandbox, s->tctx.mode, &strict);
    s->tctx.allow_net = s->cfg.tool_network && !strict;
    s->tctx.web_enabled = (s->cfg.web_tools < 0) ? (!strcmp(s->provider, "openrouter")) : (s->cfg.web_tools > 0);
    if (strcmp(prev_prov, s->provider) != 0) agent_refresh_route(s);
    if (su) config_save_user(&s->cfg);
    if (sp) config_save_project(&s->cfg, s->tctx.cwd);
}

static const char *scope_arg(char *arg, bool allow_proj, bool *out_so, bool *out_pr) {
    bool so = tui_strip_flag(arg, "--session"), pr = allow_proj && tui_strip_flag(arg, "--project");
    if (out_so) *out_so = so;
    if (out_pr) *out_pr = pr;
    return so ? "session" : pr ? "project" : "user";
}

void tui_set_cfg(TuiState *t, const char *k, const char *v, bool su, bool sp, const char *okm) {
    if (!strcmp(k, "permission_mode")) { bool ok = false; if (parse_mode_id(v, &ok) == MODE_PLAN && ok && !t->s->cfg.plan_mode) { tui_add_notice(t, "plan mode is disabled in settings", 1); return; } }
    Buf err; buf_init(&err);
    if (setting_apply(&t->s->cfg, k, v, sp, &err) != 0) { tui_add_notice(t, err.data ? err.data : "invalid value", 2); buf_free(&err); return; }
    sync_session_cfg(t, su, sp);
    if (okm && *okm) { tui_add_notice(t, okm, 0); buf_free(&err); return; }
    AgentSession *s = t->s; const char *sc = sp ? " [project]" : (!su ? " (this session)" : ""); char msg[512];
    if (!strcmp(k, "default_model")) {
        char mlbl[260]; tui_format_model_label(&s->cfg, s->provider, s->model, s->variant, mlbl, sizeof(mlbl));
        snprintf(msg, sizeof(msg), "model -> %s%s", mlbl, sp ? " [project]" : (!su ? " (this session)" : " (saved)"));
    } else if (!strcmp(k, "permission_mode")) snprintf(msg, sizeof(msg), "mode -> %s%s", mode_id_name(s->tctx.mode), !su ? " (this session)" : "");
    else if (!strcmp(k, "provider")) snprintf(msg, sizeof(msg), "provider -> %s", s->provider);
    else if (!strcmp(k, "reasoning_effort")) snprintf(msg, sizeof(msg), "effort -> %s%s", s->effort[0] ? s->effort : "default", sc);
    else if (!strcmp(k, "model_variant")) snprintf(msg, sizeof(msg), "variant -> %s%s", s->variant[0] ? s->variant : "off", sc);
    else if (!strcmp(k, "max_agents")) {
        if (s->cfg.max_agents <= 1) snprintf(msg, sizeof(msg), "max_agents -> %s%s", s->cfg.max_agents == 0 ? "off (0)" : "1 (solo)", sc);
        else snprintf(msg, sizeof(msg), "max_agents -> %zu%s", s->cfg.max_agents, sc);
    }
    else if (!strcmp(k, "subagent_model")) {
        char sm[260] = ""; if (s->cfg.subagent_model && *s->cfg.subagent_model) { char tp[64], tm[160]; tui_resolve_subagent_target(s, tp, sizeof(tp), tm, sizeof(tm)); tui_format_model_label(&s->cfg, tp, tm, "", sm, sizeof(sm)); }
        snprintf(msg, sizeof(msg), "subagent_model -> %s%s%s%s", s->cfg.subagent_model_mode ? s->cfg.subagent_model_mode : "inherit", sm[0] ? " -> " : "", sm, sc);
    } else if (!strcmp(k, "subagent_effort")) {
        const char *se = s->cfg.subagent_effort;
        snprintf(msg, sizeof(msg), "subagent_effort -> %s%s%s%s", s->cfg.subagent_effort_mode ? s->cfg.subagent_effort_mode : "inherit", (se && *se) ? " -> " : "", (se && *se) ? se : "", sc);
    } else { Buf vb; buf_init(&vb); setting_get(&s->cfg, k, &vb); snprintf(msg, sizeof(msg), "%s -> %s%s", k, vb.data ? vb.data : v, sc); buf_free(&vb); }
    tui_add_notice(t, msg, 0); buf_free(&err);
}

void tui_toggle_dashboard(TuiState *t) {
    if (t->modal.type == MODAL_PICKER && t->modal.dashboard) { tui_modal_clear(&t->modal); return; }
    AgentSession *s = t->s; SessionMeta *cwd_it = NULL, *it = NULL; size_t cwd_n = 0, n = 0, shown = 0;
    session_list(s->tctx.cwd, false, 1, &cwd_it, &cwd_n); free(cwd_it);
    session_list(NULL, true, 40, &it, &n);
    for (size_t i = 0; i < n; i++) if (strcmp(it[i].id, s->session_id) != 0) shown++;
    const char *body = shown == 0 ? "No saved sessions yet \xc2\xb7 select + New session or Esc to chat" :
        cwd_n == 0 ? "No chats in this folder \xc2\xb7 showing recent sessions from all folders" : "Select a session or start new (type to filter)";
    tui_open_picker(t, ACT_DASH, "Dashboard \xc2\xb7 Sessions", body, true); t->modal.searchable = true;
    tui_modal_add_item(&t->modal, "+ New session", "__dash_new", t->cwd_disp, false);
    if (cwd_n > 0) tui_modal_add_item(&t->modal, "Resume in current folder", "__dash_resume", "/resume", false);
    if (t->busy || s->turns > 0) {
        char clbl[96]; snprintf(clbl, sizeof(clbl), "* Current session (%.8s)", s->session_id);
        tui_modal_add_item(&t->modal, clbl, "__dash_cur", t->busy ? "working \xc2\xb7 Ctrl+X stops" : "active session", false);
    }
    for (size_t i = 0; i < n; i++) {
        if (!strcmp(it[i].id, s->session_id)) continue;
        char cdisp[PATH_MAX], h[PATH_MAX + 64]; tui_tildify_path(it[i].cwd, cdisp, sizeof(cdisp));
        snprintf(h, sizeof(h), "%s \xc2\xb7 %zut", cdisp[0] ? cdisp : ".", it[i].turns);
        tui_modal_add_item(&t->modal, it[i].title[0] ? it[i].title : (it[i].first_prompt[0] ? it[i].first_prompt : it[i].id), it[i].id, h, false);
    }
    free(it);
}

void tui_open_keyhelp(TuiState *t, bool with_cmds) {
    Buf b; buf_init(&b);
    if (with_cmds) {
        buf_puts(&b, "Commands:\n");
        for (size_t i = 0; i < TUI_N_COMMANDS; i++) buf_printf(&b, "  %-18s %s\n", TUI_COMMANDS[i].name, TUI_COMMANDS[i].desc);
        buf_puts(&b, "\n");
    }
    buf_puts(&b, "Shortcuts:\n");
    for (size_t i = 0; i < TUI_N_KEYMAP; i++) buf_printf(&b, "  %-20s %s\n", TUI_KEYMAP[i].keys, TUI_KEYMAP[i].act);
    tui_open_text_modal(t, with_cmds ? "Help \xc2\xb7 Commands & Shortcuts" : "Keyboard & Mouse Shortcuts", b.data); buf_free(&b);
}

static bool validate_effort(TuiState *t, const char *prov, const char *model, const char *raw_arg, bool allow_inherit, char *err_msg, size_t cap) {
    if (!raw_arg || !*raw_arg || !strcasecmp(raw_arg, "default")) return true;
    if (allow_inherit && (!strcasecmp(raw_arg, "inherit") || !strcasecmp(raw_arg, "same"))) return true;
    char eb[32];
    if (!resolve_effort(raw_arg, eb, sizeof(eb))) { snprintf(err_msg, cap, "unknown effort '%s'", raw_arg); return false; }
    char lv[8][16], disp[192], avail[160] = "";
    size_t nl = model_reasoning_levels(&t->s->cfg, prov, model, lv, 8);
    display_model_id(&t->s->cfg, prov, model, "", disp, sizeof(disp));
    if (nl == 0) { snprintf(err_msg, cap, "%s has no configurable reasoning effort levels (use %s)", disp, allow_inherit ? "inherit/default" : "default"); return false; }
    for (size_t i = 0; i < nl; i++) if (!strcmp(lv[i], eb)) return true;
    for (size_t i = 0; i < nl; i++) { if (i > 0) strncat(avail, ", ", sizeof(avail) - strlen(avail) - 1); strncat(avail, lv[i], sizeof(avail) - strlen(avail) - 1); }
    snprintf(err_msg, cap, "effort '%s' not supported for %s (available: %s)", raw_arg, disp, avail);
    return false;
}

static size_t populate_model_picker(TuiState *t, const char *val_prefix) {
    AgentSession *s = t->s;
    CatalogModel *models = NULL; size_t nm = 0, sel_idx = 0;
    list_all_models(&s->cfg, s->provider, &models, &nm);
    for (size_t i = 0; i < nm; i++) {
        char disp[192], hint[160], cb[24] = "", val[320];
        display_model_id(&s->cfg, models[i].provider, models[i].id, "", disp, sizeof(disp));
        if (models[i].ctx > 0) tui_fmt_tok((uint64_t)models[i].ctx, cb, sizeof(cb));
        bool loc = is_localhost_provider(&s->cfg, models[i].provider);
        snprintf(hint, sizeof(hint), "%s%s%s%s%s%s%s", models[i].provider ? models[i].provider : "", loc ? " \xc2\xb7 local" : "", cb[0] ? " \xc2\xb7 " : "", cb,
                 !strcmp(models[i].provider ? models[i].provider : "", "openrouter") ? (models[i].paid ? " \xc2\xb7 paid" : " \xc2\xb7 free") : "",
                 models[i].vision ? " \xc2\xb7 vision" : "", models[i].pdf ? " \xc2\xb7 pdf" : "");
        snprintf(val, sizeof(val), "%s%s:%s", val_prefix, models[i].provider, models[i].id);
        if (!strcmp(models[i].provider, s->provider) && !strcmp(models[i].id, s->model)) sel_idx = t->modal.n_items;
        tui_modal_add_item(&t->modal, disp, val, hint, false);
    }
    catalog_models_free(models, nm);
    return sel_idx;
}

static void open_bundled_doc(TuiState *t, const char *fn) {
    char exe[PATH_MAX] = "", p[PATH_MAX]; bool has_exe = false;
#ifdef __APPLE__
    uint32_t sz = (uint32_t)sizeof(exe); has_exe = (_NSGetExecutablePath(exe, &sz) == 0);
#else
    ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1); if (rl > 0) { exe[rl] = '\0'; has_exe = true; }
#endif
    Buf fb; buf_init(&fb); tui_join_cwd(p, sizeof(p), t->s->tctx.cwd, fn);
    bool loaded = (read_file_buf(p, 256 * 1024, &fb) == 0 && fb.data && fb.len > 0);
    if (!loaded && has_exe) {
        char real_exe[PATH_MAX]; if (!realpath(exe, real_exe)) snprintf(real_exe, sizeof(real_exe), "%s", exe);
        char *sl = strrchr(real_exe, '/');
        if (sl) { *sl = '\0'; snprintf(p, sizeof(p), "%s/../%s", real_exe, fn); loaded = (read_file_buf(p, 256 * 1024, &fb) == 0 && fb.data && fb.len > 0);
            if (!loaded) { snprintf(p, sizeof(p), "%s/../share/bscode/%s", real_exe, fn); loaded = (read_file_buf(p, 256 * 1024, &fb) == 0 && fb.data && fb.len > 0); } }
    }
    if (!loaded) { BsPaths bp; bs_paths_get(&bp); snprintf(p, sizeof(p), "%s/docs/%s", bp.bs_home, fn); loaded = (read_file_buf(p, 256 * 1024, &fb) == 0 && fb.data && fb.len > 0); }
    if (!loaded) {
        buf_clear(&fb);
        if (!strcmp(fn, "COMMANDS.md")) { buf_puts(&fb, "Commands:\n"); for (size_t i = 0; i < TUI_N_COMMANDS; i++) buf_printf(&fb, "  %-18s %s\n", TUI_COMMANDS[i].name, TUI_COMMANDS[i].desc); buf_puts(&fb, "\nShortcuts:\n"); for (size_t i = 0; i < TUI_N_KEYMAP; i++) buf_printf(&fb, "  %-20s %s\n", TUI_KEYMAP[i].keys, TUI_KEYMAP[i].act); }
        else if (!strcmp(fn, "CHANGELOG.md")) buf_printf(&fb, "%s v%s Changelog\n\nv%s\n  - Consolidate modules, 2x core/TUI speedups, 250K hybrid compaction, chat_search tool\n\nv2.2.0\n  - Background jobs (/bg, Ctrl+B), expanded thinking (Ctrl+E), queue edit/cancel\n", BS_NAME, BS_VERSION, BS_VERSION);
        else buf_printf(&fb, "%s v%s\nRun %s --help for CLI usage or /help for commands.\n", BS_NAME, BS_VERSION, BS_COMMAND);
    }
    tui_open_text_modal(t, fn, fb.data ? fb.data : BS_NAME " v" BS_VERSION "\n"); buf_free(&fb);
}

static bool parse_1based_idx(const char *s, size_t max_n, size_t *out_idx) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return false;
    char *ep = NULL; long v = strtol(s, &ep, 10); if (ep == s) return false;
    while (*ep == ' ' || *ep == '\t') ep++;
    if (*ep != '\0' || v < 1 || (size_t)v > max_n) return false;
    *out_idx = (size_t)(v - 1); return true;
}

static void exec_info_cmd(TuiState *t, const char *cmd, char *arg) {
    AgentSession *s = t->s; Buf b; buf_init(&b); const char *ttl = NULL;
    if (!strcmp(cmd, "/context")) {
        char mlbl[260]; tui_format_model_label(&s->cfg, s->provider, s->model, s->variant, mlbl, sizeof(mlbl)); ttl = "Context";
        buf_printf(&b, "context: %llu / %zu\nmodel: %s\neffort: %s\ntransport: %s\nmode: %s (%s)\nnetwork: %s\nhidden: %zu paths\n",
                   (unsigned long long)(s->last_stats.prompt_tokens + s->last_stats.completion_tokens), context_window_for(&s->cfg, s->provider, s->model), mlbl,
                   s->effort[0] ? s->effort : "default", s->transport[0] ? s->transport : "direct", mode_id_name(s->tctx.mode), sandbox_preset_name(s->tctx.sandbox),
                   s->cfg.tool_network ? "allowed" : "blocked", s->tctx.hidden.n_paths);
    } else if (!strcmp(cmd, "/history")) { ttl = "Prompt history"; if (!t->n_history) buf_puts(&b, "no prompts yet\n"); for (size_t i = 0; i < t->n_history; i++) buf_printf(&b, "%3zu  %s\n", i + 1, t->history[i]); }
    else if (!strcmp(cmd, "/session-info")) {
        char mlbl[260]; tui_format_model_label(&s->cfg, s->provider, s->model, s->variant, mlbl, sizeof(mlbl)); ttl = "Session info";
        buf_printf(&b, "id: %s\nfolder: %s\nfile: %s\nmodel: %s\ntransport: %s\nmode: %s\nturns: %zu\ntokens: %llu in \xc2\xb7 %llu out\n",
                   s->session_id, s->tctx.cwd, s->session_file, mlbl, s->transport[0] ? s->transport : "direct", mode_id_name(s->tctx.mode),
                   s->turns, (unsigned long long)s->total_in, (unsigned long long)s->total_out);
    } else if (!strcmp(cmd, "/usage")) { ttl = "Usage"; if (session_usage_report(s->session_id, s->tctx.cwd, -1, false, &b) != 0) buf_printf(&b, "totals: %llu prompt \xc2\xb7 %llu completion\n", (unsigned long long)s->total_in, (unsigned long long)s->total_out); }
    else if (!strcmp(cmd, "/mcps")) { ttl = "MCP servers"; if (!s->cfg.n_mcp_servers) buf_puts(&b, "none\n"); for (size_t i = 0; i < s->cfg.n_mcp_servers; i++) buf_printf(&b, "%s %-18s %s\n", s->cfg.mcp_servers[i].enabled ? "*" : "o", s->cfg.mcp_servers[i].name, s->cfg.mcp_servers[i].url ? s->cfg.mcp_servers[i].url : (s->cfg.mcp_servers[i].command ? s->cfg.mcp_servers[i].command : "")); }
    else if (!strcmp(cmd, "/peers")) { ttl = "Peers"; peers_status_summary(&s->cfg, &b); if (!b.len) buf_puts(&b, "no peers configured\n"); }
    else if (!strcmp(cmd, "/sync")) { ttl = "Sync"; bool pl = tui_strip_flag(arg, "--pull"), ps = tui_strip_flag(arg, "--push"), cw = tui_strip_flag(arg, "--cwd"); if (!pl && !ps) pl = ps = true; peers_sync(&s->cfg, *arg ? arg : NULL, pl, ps, cw ? s->tctx.cwd : NULL, !cw, 30, false, false, false, &b); if (!b.len) buf_puts(&b, "done\n"); }
    else if (!strcmp(cmd, "/doctor")) {
        ttl = "Doctor"; char *k = get_api_key(&s->cfg, s->provider);
        buf_printf(&b, "[%c] sandbox: %s\n[%c] tool_network: %s\n[%c] %s key: %s\nfull: %s doctor\n", s->tctx.sandbox != SANDBOX_DANGER_FULL_ACCESS ? 'x' : '!', sandbox_preset_name(s->tctx.sandbox), !s->cfg.tool_network ? 'x' : '!', s->cfg.tool_network ? "ALLOWED" : "blocked", k ? 'x' : '!', s->provider, k ? "configured" : "missing", BS_COMMAND);
        free(k);
    } else if (!strcmp(cmd, "/skills")) { ttl = "Skills"; SkillInfo *sk = NULL; size_t ns = 0; discover_skills(s->tctx.cwd, s->cfg.agents_skills, &sk, &ns); buf_printf(&b, "%zu skills:\n", ns); for (size_t i = 0; i < ns; i++) buf_printf(&b, "%s  %s\n", sk[i].name, sk[i].description ? sk[i].description : ""); free_skills(sk, ns); }
    else if (!strcmp(cmd, "/transcript")) { ttl = "Transcript"; for (size_t i = 0; i < t->n_entries; i++) buf_printf(&b, "%s\n\n", t->entries[i].text.data ? t->entries[i].text.data : ""); }
    else if (!strcmp(cmd, "/find")) { if (!*arg) tui_add_notice(t, "usage: /find <text>", 1); else { ttl = "Find"; for (size_t i = 0; i < t->n_entries; i++) { const char *tx = t->entries[i].text.data ? t->entries[i].text.data : ""; if (strcasestr(tx, arg)) buf_printf(&b, "#%zu %s\n", i + 1, tx); } if (!b.len) buf_puts(&b, "no matches\n"); } }
    else if (!strcmp(cmd, "/bg")) {
        ttl = "Background jobs"; BgJobTable *tbl = s->tctx.bg_jobs;
        if (!tbl) buf_puts(&b, "no background jobs\n");
        else {
            pthread_mutex_lock(&tbl->mu); if (!tbl->len) buf_puts(&b, "no background jobs\n");
            for (size_t i = 0; i < tbl->len; i++) {
                const BgJob *j = tbl->jobs[i]; uint64_t end = j->done ? j->finished_ms : now_ms();
                char db[24]; tui_fmt_dur(end >= j->started_ms ? end - j->started_ms : 0, db, sizeof(db));
                if (j->done) buf_printf(&b, "%-8s exit=%-3d %6s %7zuB  %s\n", j->id, j->exit_code, db, j->output_bytes, j->cmd ? j->cmd : "");
                else buf_printf(&b, "%-8s running  %6s %7zuB  %s\n", j->id, db, j->output_bytes, j->cmd ? j->cmd : "");
            }
            pthread_mutex_unlock(&tbl->mu);
        }
    } else if (!strcmp(cmd, "/privacy")) {
        ttl = "Privacy"; char base[256]; base_url_for_provider(&s->cfg, s->provider, base, sizeof(base)); BsPaths bp; bs_paths_get(&bp);
        buf_printf(&b, "model calls: %s (%s)\ntelemetry: none\nshell: %s\nkeys: %s\nsessions: %s\n", s->provider, base, s->cfg.tool_network ? "network allowed" : "sandboxed", bp.keys_file, bp.bs_home);
    } else if (!strcmp(cmd, "/tutorial")) {
        ttl = "Quick tips";
        buf_puts(&b, " \xe2\x80\xa2 Shift+Tab cycles modes.\n \xe2\x80\xa2 !cmd runs a local shell command.\n \xe2\x80\xa2 Ctrl+E toggles thinking; Ctrl+O expands blocks.\n \xe2\x80\xa2 Ctrl+B backgrounds a running command (/bg).\n \xe2\x80\xa2 Prompts while busy are queued (/queue).\n \xe2\x80\xa2 @file.png or /image <path> attaches images.\n \xe2\x80\xa2 /compact frees context.\n");
    } else tui_add_notice(t, "unknown command. /help lists commands", 1);
    if (ttl) tui_open_text_modal(t, ttl, b.data ? b.data : "");
    buf_free(&b);
}

void tui_exec_slash_command(TuiState *t, const char *raw_line) {
    AgentSession *s = t->s; char *copy = bs_strdup(raw_line); trim_ascii(copy);
    char *sp = strpbrk(copy, " \t\n"); if (sp) { *sp++ = '\0'; trim_ascii(sp); }
    const char *cmd = tui_canonical_cmd(copy); char arg[1024]; snprintf(arg, sizeof(arg), "%s", sp ? sp : "");

    if (!strcmp(cmd, "/help") || !strcmp(cmd, "/shortcuts")) tui_open_keyhelp(t, !strcmp(cmd, "/help"));
    else if (!strcmp(cmd, "/plan") || !strcmp(cmd, "/ask") || !strcmp(cmd, "/dont-ask")) {
        bool so = tui_strip_flag(arg, "--session");
        if (!strcmp(cmd, "/plan") && !s->cfg.plan_mode) tui_add_notice(t, "plan mode is disabled in settings", 1);
        else { tui_set_cfg(t, "permission_mode", cmd + 1, !so, false, NULL); if (!strcmp(cmd, "/plan") && *arg) tui_start_turn(t, arg, NULL, 0); }
    } else if (!strcmp(cmd, "/auto")) {
        bool so = tui_strip_flag(arg, "--session");
        tui_set_cfg(t, "permission_mode", (s->tctx.mode == MODE_AUTO) ? "ask" : "auto", !so, false, NULL);
    } else if (!strcmp(cmd, "/always-approve")) {
        bool so = tui_strip_flag(arg, "--session");
        if (s->tctx.mode == MODE_ALWAYS_APPROVE) tui_set_cfg(t, "permission_mode", "ask", !so, false, NULL);
        else {
            tui_open_yesno(t, ACT_MODE, "Enable always-approve?", "Disables sandbox and approvals.", "Stay in current mode", "cancel", "Enable always-approve", "always-approve");
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
        }
    } else if (!strcmp(cmd, "/mode")) {
        bool so = tui_strip_flag(arg, "--session");
        if (*arg) tui_set_cfg(t, "permission_mode", arg, !so, false, NULL);
        else {
            tui_open_picker(t, ACT_MODE, so ? "Permission mode (this session)" : "Permission mode", NULL, false);
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            static const char *const ms[5][2] = {{"ask","asks before edits"},{"plan","read-only"},{"auto","workspace-write"},{"dont-ask","declines asks"},{"always-approve","no sandbox"}};
            for (int i = 0; i < 5; i++) if (s->cfg.plan_mode || strcmp(ms[i][0], "plan") != 0) tui_modal_add_item(&t->modal, ms[i][0], ms[i][0], ms[i][1], false);
        }
    } else if (!strcmp(cmd, "/subagent-view")) {
        if (t->n_subagents > 0) tui_subagent_open_latest(t);
        else tui_add_notice(t, "no subagents in this session", 1);
    } else if (!strcmp(cmd, "/model")) {
        bool so = tui_strip_flag(arg, "--session");
        if (*arg) tui_set_cfg(t, "default_model", arg, !so, false, NULL);
        else {
            char ttl[128]; snprintf(ttl, sizeof(ttl), "Choose model%s", so ? " (this session)" : "");
            tui_open_picker(t, ACT_MODEL, ttl, NULL, false); t->modal.searchable = true;
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            size_t sel_idx = populate_model_picker(t, "");
            tui_modal_add_item(&t->modal, "Other model id...", "__custom_model", "enter any provider:model id", false);
            t->modal.pick_idx = sel_idx;
        }
    } else if (!strcmp(cmd, "/provider")) {
        if (*arg) tui_set_cfg(t, "provider", arg, true, false, NULL);
        else {
            tui_open_picker(t, ACT_PROVIDER, "Select provider", NULL, false); t->modal.searchable = true;
            tui_modal_add_item(&t->modal, "openrouter", "openrouter", "OpenRouter API", false);
            for (size_t i = 0; i < s->cfg.n_providers; i++) tui_modal_add_item(&t->modal, s->cfg.providers[i].name, s->cfg.providers[i].name, s->cfg.providers[i].base_url ? s->cfg.providers[i].base_url : "", false);
        }
    } else if (!strcmp(cmd, "/effort")) {
        bool so = false; const char *sa = scope_arg(arg, false, &so, NULL);
        if (*arg) { char emsg[256]; if (!validate_effort(t, s->provider, s->model, arg, false, emsg, sizeof(emsg))) tui_add_notice(t, emsg, 1); else tui_set_cfg(t, "reasoning_effort", arg, !so, false, NULL); }
        else {
            char disp[192], lv[8][16], body[260]; size_t nl = model_reasoning_levels(&s->cfg, s->provider, s->model, lv, 8);
            display_model_id(&s->cfg, s->provider, s->model, "", disp, sizeof(disp));
            snprintf(body, sizeof(body), "Current: %s \xc2\xb7 model: %s%s", s->effort[0] ? s->effort : "default", disp, nl == 0 ? " (no configurable levels)" : "");
            tui_open_picker(t, ACT_SETTINGS, "Reasoning effort", body, false); snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", sa);
            tui_modal_add_item(&t->modal, "default", "reasoning_effort=off", "provider/model default", false);
            for (size_t i = 0; i < nl; i++) { char v[64]; snprintf(v, sizeof(v), "reasoning_effort=%.15s", lv[i]); tui_modal_add_item(&t->modal, lv[i], v, "", false); }
        }
    } else if (!strcmp(cmd, "/variant")) {
        bool so = false, pr = false; const char *sa = scope_arg(arg, true, &so, &pr);
        if (*arg) tui_set_cfg(t, "model_variant", arg, !so && !pr, pr, NULL);
        else {
            char body[128]; snprintf(body, sizeof(body), "Current: %s", s->variant[0] ? s->variant : "off");
            tui_open_picker(t, ACT_SETTINGS, "Model variant", body, false); snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", sa);
            static const char *const vs[4][2] = {{"off","no variant suffix"},{"nitro","throughput priority"},{"floor","lowest price"},{"exacto","tool-calling accuracy"}};
            for (size_t i = 0; i < 4; i++) { char pv[64]; snprintf(pv, sizeof(pv), "model_variant=%s", vs[i][0]); tui_modal_add_item(&t->modal, vs[i][0], pv, vs[i][1], false); }
        }
    } else if (!strcmp(cmd, "/fallback")) {
        bool so = false, pr = false; scope_arg(arg, true, &so, &pr);
        if (*arg) tui_set_cfg(t, "fallback_models", arg, !so && !pr, pr, NULL);
        else { Buf cur, msg; buf_init(&cur); buf_init(&msg); setting_get(&s->cfg, "fallback_models", &cur); buf_printf(&msg, "fallback_models = %s (usage: /fallback <m1,m2|default|none> [--session|--project])", cur.data ? cur.data : "null"); tui_add_notice(t, msg.data, 0); buf_free(&cur); buf_free(&msg); }
    } else if (!strcmp(cmd, "/subagents")) {
        bool so = false, pr = false; const char *sa = scope_arg(arg, true, &so, &pr);
        if (*arg) tui_set_cfg(t, "subagent_model", arg, !so && !pr, pr, NULL);
        else {
            char body[256]; snprintf(body, sizeof(body), "Current: %s%s%s", s->cfg.subagent_model_mode ? s->cfg.subagent_model_mode : "inherit", s->cfg.subagent_model ? " -> " : "", s->cfg.subagent_model ? s->cfg.subagent_model : "");
            tui_open_picker(t, ACT_SETTINGS, "Subagent model", body, false); t->modal.searchable = true;
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", sa);
            tui_modal_add_item(&t->modal, "inherit", "subagent_model=inherit", "same as parent model", false);
            for (size_t i = 0; i < s->cfg.n_subagent_model_opts; i++) {
                const SubagentOption *o = &s->cfg.subagent_model_opts[i];
                if (o->model && *o->model) { char pv[256]; snprintf(pv, sizeof(pv), "subagent_model=%s", o->model); tui_modal_add_item(&t->modal, o->name && *o->name ? o->name : o->model, pv, o->note ? o->note : o->model, false); }
            }
            populate_model_picker(t, "subagent_model=");
        }
    } else if (!strcmp(cmd, "/subagent-effort")) {
        bool so = false, pr = false; const char *sa = scope_arg(arg, true, &so, &pr);
        char tp[64], tm[160], disp[192], lv[8][16]; tui_resolve_subagent_target(s, tp, sizeof(tp), tm, sizeof(tm));
        size_t nl = model_reasoning_levels(&s->cfg, tp, tm, lv, 8); display_model_id(&s->cfg, tp, tm, "", disp, sizeof(disp));
        if (*arg) { char emsg[256]; const char *nv = !strcasecmp(arg, "default") ? "inherit" : arg; if (!validate_effort(t, tp, tm, nv, true, emsg, sizeof(emsg))) tui_add_notice(t, emsg, 1); else tui_set_cfg(t, "subagent_effort", nv, !so && !pr, pr, NULL); }
        else {
            char body[280]; snprintf(body, sizeof(body), "Current: %s%s%s \xc2\xb7 model: %s%s", s->cfg.subagent_effort_mode ? s->cfg.subagent_effort_mode : "inherit", s->cfg.subagent_effort ? " -> " : "", s->cfg.subagent_effort ? s->cfg.subagent_effort : "", disp, nl == 0 ? " (no configurable levels)" : "");
            tui_open_picker(t, ACT_SETTINGS, "Subagent effort", body, false); snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", sa);
            tui_modal_add_item(&t->modal, "inherit", "subagent_effort=inherit", "same as parent effort", false);
            for (size_t i = 0; i < nl; i++) { char pv[64]; snprintf(pv, sizeof(pv), "subagent_effort=%.15s", lv[i]); tui_modal_add_item(&t->modal, lv[i], pv, "", false); }
        }
    } else if (!strcmp(cmd, "/max-agents")) {
        bool so = tui_strip_flag(arg, "--session"), pr = tui_strip_flag(arg, "--project");
        if (so && pr) tui_add_notice(t, "use either --session or --project", 1);
        else if (!*arg) { char m[192]; snprintf(m, sizeof(m), "max_agents = %zu%s \xc2\xb7 max_subagents = %zu \xc2\xb7 usage: /max-agents <n|off> [--session|--project]", s->cfg.max_agents, s->cfg.max_agents == 0 ? " (off)" : s->cfg.max_agents == 1 ? " (solo)" : "", s->cfg.max_subagents); tui_add_notice(t, m, 0); }
        else tui_set_cfg(t, "max_agents", (!strcasecmp(arg, "off") || !strcasecmp(arg, "default") || !strcasecmp(arg, "none")) ? "0" : arg, !so && !pr, pr, NULL);
    } else if (!strcmp(cmd, "/resume")) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else {
            SessionMeta *it = NULL; size_t n = 0; bool fb = false; session_list(s->tctx.cwd, false, 40, &it, &n);
            if (!n) { session_list(NULL, true, 40, &it, &n); fb = (n > 0); }
            tui_open_picker(t, ACT_RESUME, "Resume session", fb ? "No chats in this folder \xc2\xb7 showing all folders" : NULL, false); t->modal.searchable = (n > 0);
            if (!n) tui_modal_add_item(&t->modal, "(no saved sessions)", "", "", false);
            else for (size_t i = 0; i < n; i++) {
                char h[PATH_MAX + 64], cdisp[PATH_MAX];
                if (fb) { tui_tildify_path(it[i].cwd, cdisp, sizeof(cdisp)); snprintf(h, sizeof(h), "%s \xc2\xb7 %zut", cdisp[0] ? cdisp : ".", it[i].turns); }
                else snprintf(h, sizeof(h), "%zu turns \xc2\xb7 %s", it[i].turns, it[i].id);
                tui_modal_add_item(&t->modal, it[i].title[0] ? it[i].title : (it[i].first_prompt[0] ? it[i].first_prompt : it[i].id), it[i].id, h, false);
            }
            free(it);
        }
    } else if (!strcmp(cmd, "/dashboard")) tui_toggle_dashboard(t);
    else if (!strcmp(cmd, "/new") || !strcmp(cmd, "/rewind")) { if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1); else tui_reset_fresh_session(t, !strcmp(cmd, "/new") ? "started new session" : "rewound to fresh chat (saved log preserved)"); }
    else if (!strcmp(cmd, "/compact")) { if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1); else tui_add_notice(t, agent_compact(s) == 0 ? "compacted conversation" : "compact failed", 0); }
    else if (!strcmp(cmd, "/copy")) {
        long n = 1, seen = 0; const char *file = NULL; char *p = strpbrk(arg, " \t");
        if (*arg) { if (p) { *p++ = '\0'; trim_ascii(p); } char *ep = NULL; long v = strtol(arg, &ep, 10); if (ep != arg && *ep == '\0' && v >= 1) { n = v; file = (p && *p) ? p : NULL; } else file = arg; }
        const char *ans = NULL; for (size_t i = t->n_entries; i > 0; i--) if (t->entries[i - 1].kind == ENT_ASST && t->entries[i - 1].text.len > 0 && ++seen == n) { ans = t->entries[i - 1].text.data; break; }
        if (!ans) tui_add_notice(t, "no assistant response to copy yet", 1);
        else if (file && *file) { char fp[PATH_MAX]; tui_join_cwd(fp, sizeof(fp), s->tctx.cwd, file); tui_add_notice(t, write_atomic(fp, ans, strlen(ans), 0644) == 0 ? "wrote response" : "write failed", 0); }
        else { Buf b64, osc; buf_init(&b64); buf_init(&osc); b64_encode((const uint8_t *)ans, strlen(ans), &b64); buf_printf(&osc, "\x1b]52;c;%s\x07", b64.data ? b64.data : ""); tui_write_all(STDOUT_FILENO, osc.data, osc.len); buf_free(&osc); buf_free(&b64); tui_add_notice(t, "copied via OSC 52", 0); }
    } else if (!strcmp(cmd, "/export")) {
        Buf md; buf_init(&md); if (session_export(s->session_id, s->tctx.cwd, false, &md) != 0) for (size_t i = 0; i < t->n_entries; i++) buf_printf(&md, "%s\n\n", t->entries[i].text.data ? t->entries[i].text.data : "");
        char outp[PATH_MAX], df[64]; snprintf(df, sizeof(df), "%s-session.md", BS_COMMAND); tui_join_cwd(outp, sizeof(outp), s->tctx.cwd, *arg ? arg : df);
        tui_add_notice(t, write_atomic(outp, md.data ? md.data : "", md.len, 0644) == 0 ? "exported transcript" : "export failed", 0); buf_free(&md);
    } else if (!strcmp(cmd, "/recap")) tui_start_turn(t, "Give a short recap of this session so far: goal, what was done, what is still open, and the next step. Do not run tools.", NULL, 0);
    else if (!strcmp(cmd, "/rename")) { if (!*arg) tui_open_input_modal(t, ACT_RENAME, "Rename session", NULL, "Enter saves \xc2\xb7 Esc cancels", false, s->session_id); else tui_add_notice(t, session_rename(s->session_id, arg) == 0 ? "session renamed" : "rename failed", 0); }
    else if (!strcmp(cmd, "/delete")) { if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1); else tui_open_yesno(t, ACT_DELETE, "Delete current session?", NULL, "Keep it", "no", "Delete and start fresh", "yes"); }
    else if (!strcmp(cmd, "/login")) tui_open_input_modal(t, ACT_LOGIN, "API key", "Saved with mode 0600.", "paste key and press Enter \xc2\xb7 Esc cancels", true, s->provider);
    else if (!strcmp(cmd, "/logout")) tui_open_yesno(t, ACT_LOGOUT, "Remove stored API key?", NULL, "Keep key", "no", "Remove key", "yes");
    else if (!strcmp(cmd, "/view-plan")) { if (!s->tctx.todos_json || !*s->tctx.todos_json) tui_add_notice(t, "no plan yet", 1); else tui_open_text_modal(t, "Plan", s->tctx.todos_json); }
    else if (!strcmp(cmd, "/image")) {
        if (!strcmp(arg, "clear")) { tui_clear_imgs(t); tui_add_notice(t, "attachments cleared", 0); }
        else if (!strcmp(arg, "paste")) tui_attach_clipboard_or_text(t);
        else if (!*arg) tui_add_notice(t, "pass an image or PDF path: /image <path>, /pdf <path>, /image paste, or drag/paste a file", 0);
        else {
            ImageAttachment att; char ie[128], full[PATH_MAX]; tui_clean_path_token(arg, strlen(arg), s->tctx.cwd, full, sizeof(full));
            if (load_image_attachment(full, &att, ie, sizeof(ie)) == 0) {
                t->pending_imgs = (ImageAttachment *)realloc(t->pending_imgs, (t->n_pending_imgs + 1) * sizeof(ImageAttachment));
                t->pending_imgs[t->n_pending_imgs++] = att; tui_add_notice(t, !strcmp(att.mime, "application/pdf") ? "attached PDF" : "attached image", 0);
            } else tui_add_notice(t, ie[0] ? ie : "attachment load failed", 1);
        }
    } else if (!strcmp(cmd, "/fullscreen") || !strcmp(cmd, "/minimal")) { t->screen_minimal = !strcmp(cmd, "/minimal"); tui_add_notice(t, t->screen_minimal ? "dashboard -> minimal" : "dashboard -> fullscreen", 0); }
    else if (!strcmp(cmd, "/mouse")) { bool nx = !strcmp(arg, "on") ? true : !strcmp(arg, "off") ? false : !t->mouse_on; t->mouse_on = nx; tui_write_all(STDOUT_FILENO, nx ? "\x1b[?1000h\x1b[?1006h" : "\x1b[?1006l\x1b[?1000l", 16); tui_add_notice(t, nx ? "mouse capture on" : "mouse capture off", 0); }
    else if (!strcmp(cmd, "/thinking")) { t->expand_thinking = !t->expand_thinking; for (size_t i = 0; i < t->n_entries; i++) if (t->entries[i].kind == ENT_THOUGHT) t->entries[i].expanded = false; tui_set_toast(t, t->expand_thinking ? "thinking expanded" : "thinking collapsed"); }
    else if (!strcmp(cmd, "/queue")) {
        size_t qidx = 0;
        if (!*arg) { Buf qb; buf_init(&qb); if (!t->n_queue) buf_puts(&qb, "nothing queued\n"); for (size_t i = 0; i < t->n_queue; i++) buf_printf(&qb, "%3zu  %s\n", i + 1, t->queue[i]); tui_open_text_modal(t, "Queued prompts", qb.data ? qb.data : ""); buf_free(&qb); }
        else if (!strcmp(arg, "clear")) { str_list_free(t->queue, t->n_queue); t->queue = NULL; t->n_queue = 0; t->editing_queue_idx = -1; tui_queue_persist(t); tui_set_toast(t, "cleared queued prompts"); }
        else if (!strcmp(arg, "send") || !strcmp(arg, "run")) {
            if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 queued prompts send automatically when turn succeeds", 1);
            else if (!t->n_queue) tui_add_notice(t, "nothing queued", 1);
            else { char *nxt = bs_strdup(t->queue[0]); tui_queue_remove(t, 0); tui_start_turn(t, nxt, NULL, 0); free(nxt); }
        }
        else if (!strncmp(arg, "edit", 4) && (arg[4] == ' ' || arg[4] == '\t' || !arg[4])) { if (parse_1based_idx(arg + 4, t->n_queue, &qidx)) tui_begin_edit_queued(t, qidx); else tui_add_notice(t, "usage: /queue edit <N>", 1); }
        else if (!strncmp(arg, "cancel", 6) && (arg[6] == ' ' || arg[6] == '\t' || !arg[6])) { if (parse_1based_idx(arg + 6, t->n_queue, &qidx)) tui_cancel_queued(t, qidx); else tui_add_notice(t, "usage: /queue cancel <N>", 1); }
        else tui_add_notice(t, "usage: /queue [send|edit <N>|cancel <N>|clear]", 1);
    } else if (!strcmp(cmd, "/update")) { Buf b; buf_init(&b); update_check_notice(&s->cfg, &b); tui_add_notice(t, b.len ? b.data : BS_NAME " v" BS_VERSION " is up to date", 0); buf_free(&b); }
    else if (!strcmp(cmd, "/quit")) t->running = false;
    else if (!strcmp(cmd, "/settings")) {
        tui_open_picker(t, ACT_SETTINGS, "Settings", "Select a setting to change or toggle", false);
        tui_modal_add_item(&t->modal, "mode", "__cmd:/mode", mode_id_name(s->tctx.mode), false);
        char mdisp[192], ma_hint[32]; display_model_id(&s->cfg, s->provider, s->model, s->variant, mdisp, sizeof(mdisp));
        tui_modal_add_item(&t->modal, "model", "__cmd:/model", mdisp, false);
        tui_modal_add_item(&t->modal, "provider", "__cmd:/provider", s->provider, false);
        tui_modal_add_item(&t->modal, "effort", "__cmd:/effort", s->effort[0] ? s->effort : "default", false);
        tui_modal_add_item(&t->modal, "variant", "__cmd:/variant", s->variant[0] ? s->variant : "off", false);
        if (s->cfg.max_agents == 0) snprintf(ma_hint, sizeof(ma_hint), "off (0)");
        else if (s->cfg.max_agents == 1) snprintf(ma_hint, sizeof(ma_hint), "1 (solo)");
        else snprintf(ma_hint, sizeof(ma_hint), "%zu", s->cfg.max_agents);
        tui_modal_add_item(&t->modal, "max_agents", "__max_agents_input", ma_hint, false);
        tui_modal_add_item(&t->modal, "network", s->cfg.tool_network ? "tool_network=false" : "tool_network=true", s->cfg.tool_network ? "allowed (toggle)" : "blocked (toggle)", false);
        tui_modal_add_item(&t->modal, "thinking", s->cfg.show_thinking ? "show_thinking_blocks=false" : "show_thinking_blocks=true", s->cfg.show_thinking ? "shown (toggle)" : "hidden (toggle)", false);
        tui_modal_add_item(&t->modal, "show full JSON", "__settings_json", "inspect all settings", false);
    } else if (!strcmp(cmd, "/release-notes") || !strcmp(cmd, "/docs") || !strcmp(cmd, "/about")) {
        const char *fn = !strcmp(cmd, "/release-notes") ? "CHANGELOG.md" : !strcmp(cmd, "/about") ? "CREDITS.md" :
            !strcasecmp(arg, "commands") ? "COMMANDS.md" : !strcasecmp(arg, "security") ? "SECURITY.md" :
            !strcasecmp(arg, "changelog") ? "CHANGELOG.md" : !strcasecmp(arg, "credits") ? "CREDITS.md" : !strcasecmp(arg, "readme") ? "README.md" : NULL;
        if (!strcmp(cmd, "/docs") && !*arg) tui_open_text_modal(t, "Bundled docs", "/docs readme\n/docs commands\n/docs security\n/docs changelog\n/docs credits\n");
        else if (!fn) tui_add_notice(t, "unknown doc (readme, commands, security, changelog, credits)", 1);
        else open_bundled_doc(t, fn);
    } else exec_info_cmd(t, cmd, arg);
    free(copy);
}
