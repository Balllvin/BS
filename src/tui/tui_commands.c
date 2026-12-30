#include "bs_agent.h"
const char *tui_canonical_cmd(const char *raw) {
    if (!raw) return "";
    static const struct { const char *a, *c; } ALIAS[] = {
        {"/?","/help"},{"/m","/model"},{"-m","/model"},{"/models","/model"},{"/clear","/new"},{"/home","/new"},{"/welcome","/new"},{"/fork","/new"},
        {"/exit","/quit"},{"/q","/quit"},{"/config","/settings"},{"/prefs","/settings"},{"/preferences","/settings"},{"/keys","/settings"},{"/cost","/usage"},
        {"/title","/rename"},{"/summarize","/recap"},{"/memory","/recap"},{"/remember","/recap"},{"/changelog","/release-notes"},{"/credits","/about"},
        {"/providers","/provider"},{"/harnesses","/harness"},{"/adapter","/lora"},{"/img","/image"},{"/pdf","/image"},{"/attach","/image"},{"/yolo","/always-approve"},{"/default","/ask"},{"/normal","/ask"},
        {"/dontask","/dont-ask"},{"/mcp","/mcps"},{"/info","/session-info"},{"/status","/session-info"},{"/log","/transcript"},{"/howto","/docs"},{"/guides","/docs"},
        {"/tour","/tutorial"},{"/onboarding","/tutorial"},{"/show-plan","/view-plan"},{"/plan-view","/view-plan"},{"/terminal-setup","/doctor"},
        {"/terminal-check","/doctor"},{"/terminal-info","/doctor"},{"/hooks","/doctor"},{"/fallbacks","/fallback"},{"/subagent","/subagents"},
        {"/subagent-model","/subagents"},{"/subeffort","/subagent-effort"},{"/maxagents","/max-agents"},{"/concurrency","/max-agents"},
        {"/parallel","/max-agents"},{"/parallel-agents","/max-agents"},{"/agents-dashboard","/dashboard"},{"/sessions","/dashboard"},{"/host","/remote"},{"/remote-host","/remote"},{"/total-agents","/max-total-agents"},
        {"/keys-help","/shortcuts"},{"/keybindings","/shortcuts"},{"/undo","/rewind"},{"/plugins","/skills"},{"/marketplace","/skills"},
        {"/jobs","/bg"},{"/bg-jobs","/bg"},{"/think-place","/reasoning"},{"/thinking-display","/reasoning"},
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
    char *p = strstr(arg, flag); if (!p) return false;
    size_t fl = strlen(flag);
    if ((p == arg || isspace((unsigned char)p[-1])) && (!p[fl] || isspace((unsigned char)p[fl]))) { memmove(p, p + fl, strlen(p + fl) + 1); trim_ascii(arg); return true; }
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
    bs_harness_cache_ui(s); harness_on_config_change(s); if (su) { config_save_user(&s->cfg); } if (sp) { config_save_project(&s->cfg, s->tctx.cwd); }
}
static const char *scope_arg(char *arg, bool allow_proj, bool *out_so, bool *out_pr) {
    bool so = tui_strip_flag(arg, "--session"), pr = allow_proj && tui_strip_flag(arg, "--project");
    if (out_so) { *out_so = so; } if (out_pr) { *out_pr = pr; }
    return so ? "session" : pr ? "project" : "user";
}
static bool reject_busy(TuiState *t) { if (!t->busy) return false; tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1); return true; }
static const char *fmt_max_agents(size_t n, char *buf, size_t cap) { if (n == 0) return "off (0)"; if (n == 1) return "1 (solo)"; snprintf(buf, cap, "%zu", n); return buf; }
void tui_cycle_mode(TuiState *t) { ModeId nxt = next_mode_id(t->s->tctx.mode); if (!t->s->cfg.plan_mode && nxt == MODE_PLAN) nxt = next_mode_id(nxt); tui_set_cfg(t, "permission_mode", mode_id_name(nxt), true, false, NULL); }
void tui_queue_start_idx(TuiState *t, size_t idx) { char *nxt = tui_queue_take(t, idx); if (!nxt) return; if (!tui_start_turn(t, nxt, NULL, 0)) tui_queue_insert(t, idx, nxt); free(nxt); }
static void add_session_item(Modal *m, const SessionMeta *sm, bool with_cwd) {
    char cdisp[PATH_MAX], h[PATH_MAX + 64];
    if (with_cwd) { tui_tildify_path(sm->cwd, cdisp, sizeof(cdisp)); snprintf(h, sizeof(h), "%s \xc2\xb7 %zut", cdisp[0] ? cdisp : ".", sm->turns); }
    else snprintf(h, sizeof(h), "%zu turns \xc2\xb7 %s", sm->turns, sm->id);
    tui_modal_add_item(m, sm->title[0] ? sm->title : (sm->first_prompt[0] ? sm->first_prompt : sm->id), sm->id, h, false);
}
void tui_set_cfg(TuiState *t, const char *k, const char *v, bool su, bool sp, const char *okm) {
    if ((!strcmp(k, "harness") || !strcmp(k, "provider") || !strcmp(k, "default_model") || !strcmp(k, "reasoning_effort") || !strcmp(k, "model_variant")) && reject_busy(t)) return;
    if (!strcmp(k, "permission_mode")) { bool ok = false; if (parse_mode_id(v, &ok) == MODE_PLAN && ok && !t->s->cfg.plan_mode) { tui_add_notice(t, "plan mode is disabled in settings", 1); return; } }
    Buf err; buf_init(&err);
    if (setting_apply(&t->s->cfg, k, v, sp, &err) != 0) { tui_add_notice(t, err.data ? err.data : "invalid value", 2); buf_free(&err); return; }
    if (!strcmp(k, "harness") && agent_set_harness(t->s, t->s->cfg.harness) != 0) { tui_add_notice(t, "failed to switch harness", 2); buf_free(&err); return; }
    if (!strcmp(k, "reasoning_display") || !strcmp(k, "show_thinking_blocks")) { t->reasoning_override = REASONING_INHERIT; t->expand_thinking = false; }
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
    else if (!strcmp(k, "max_agents")) { char ma[32]; snprintf(msg, sizeof(msg), "max_agents -> %s%s", fmt_max_agents(s->cfg.max_agents, ma, sizeof(ma)), sc); }
    else if (!strcmp(k, "max_total_agents")) { char ma[32]; snprintf(msg, sizeof(msg), "max_total_agents -> %s%s", fmt_max_agents(s->cfg.max_total_agents, ma, sizeof(ma)), sc); }
    else if (!strcmp(k, "subagent_model")) {
        char sm[260] = ""; if (s->cfg.subagent_model && *s->cfg.subagent_model) { char tp[64], tm[160]; tui_resolve_subagent_target(s, tp, sizeof(tp), tm, sizeof(tm)); tui_format_model_label(&s->cfg, tp, tm, "", sm, sizeof(sm)); }
        snprintf(msg, sizeof(msg), "subagent_model -> %s%s%s%s", s->cfg.subagent_model_mode ? s->cfg.subagent_model_mode : "inherit", sm[0] ? " -> " : "", sm, sc);
    } else if (!strcmp(k, "subagent_effort")) {
        const char *se = s->cfg.subagent_effort;
        snprintf(msg, sizeof(msg), "subagent_effort -> %s%s%s%s", s->cfg.subagent_effort_mode ? s->cfg.subagent_effort_mode : "inherit", (se && *se) ? " -> " : "", (se && *se) ? se : "", sc);
    } else if (!strcmp(k, "remote_host")) snprintf(msg, sizeof(msg), "remote_host -> %s (%s)", (s->cfg.remote_host && *s->cfg.remote_host) ? s->cfg.remote_host : "local", (su && tui_sync_client_remote(&s->cfg, s->cfg.remote_host)) ? "synced to client \xc2\xb7 next launch" : "applies next launch");
    else { Buf vb; buf_init(&vb); setting_get(&s->cfg, k, &vb); snprintf(msg, sizeof(msg), "%s -> %s%s", k, vb.data ? vb.data : v, sc); buf_free(&vb); }
    tui_add_notice(t, msg, 0); buf_free(&err);
}
static bool dash_sid_open(const TuiState *t, const char *sid) {
    if (!sid || !*sid) return false;
    if (t->s && !strcmp(t->s->session_id, sid)) return true;
    for (size_t i = 0; i < t->n_bg_chats; i++) if (t->bg_chats[i] && t->bg_chats[i]->s && !strcmp(t->bg_chats[i]->s->session_id, sid)) return true;
    return false;
}
static void fmt_chat_hint(bool busy, size_t nsub, const char *idle_lbl, char *out, size_t cap) {
    if (busy && nsub > 0) snprintf(out, cap, "\xe2\x97\x8f running \xc2\xb7 %zu sub", nsub);
    else if (busy) snprintf(out, cap, "\xe2\x97\x8f running");
    else if (nsub > 0) snprintf(out, cap, "\xe2\x97\x8f %zu sub", nsub);
    else snprintf(out, cap, "%s", idle_lbl);
}
void tui_toggle_dashboard(TuiState *t) {
    if (t->modal.type == MODAL_PICKER && t->modal.dashboard) { tui_modal_clear(&t->modal); return; }
    AgentSession *s = t->s; SessionMeta *cwd_it = NULL, *it = NULL; size_t cwd_n = 0, n = 0;
    session_list(s->tctx.cwd, false, 1, &cwd_it, &cwd_n); free(cwd_it);
    session_list(NULL, true, 40, &it, &n);
    tui_open_picker(t, ACT_DASH, "Dashboard \xc2\xb7 Sessions", "Type below + Enter for new chat \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 select session \xc2\xb7 Ctrl+F filter \xc2\xb7 Esc close", true);
    t->modal.searchable = true; t->modal.filter_focus = false;
    size_t asub = bs_agent_active_sub_count(s);
    if (t->busy || asub > 0 || t->n_entries > 0 || s->turns > 0) {
        char title[128], ah[64]; tui_chat_first_prompt(t->entries, t->n_entries, title, sizeof(title));
        fmt_chat_hint(t->busy, asub, "active", ah, sizeof(ah));
        tui_modal_add_item(&t->modal, title, "__dash_cur", ah, false);
    }
    for (size_t i = 0; i < t->n_bg_chats; i++) {
        TuiBgChat *bg = t->bg_chats[i]; if (!bg) continue;
        char bval[32], bh[64]; snprintf(bval, sizeof(bval), "__bg:%zu", i);
        fmt_chat_hint(bg->busy, bg->s ? bs_agent_active_sub_count(bg->s) : 0, "open", bh, sizeof(bh));
        tui_modal_add_item(&t->modal, bg->title[0] ? bg->title : "(new chat)", bval, bh, false);
    }
    tui_modal_add_item(&t->modal, "+ New session", "__dash_new", t->cwd_disp, false);
    if (cwd_n > 0) tui_modal_add_item(&t->modal, "Resume in current folder", "__dash_resume", "/resume", false);
    for (size_t i = 0; i < n; i++) if (!dash_sid_open(t, it[i].id)) add_session_item(&t->modal, &it[i], true);
    free(it);
}
void tui_open_keyhelp(TuiState *t, bool with_cmds) {
    Buf b; buf_init(&b);
    if (with_cmds) { buf_puts(&b, "Commands:\n"); for (size_t i = 0; i < TUI_N_COMMANDS; i++) buf_printf(&b, "  %-18s %s\n", TUI_COMMANDS[i].name, TUI_COMMANDS[i].desc); buf_puts(&b, "\n"); }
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
    AgentSession *s = t->s; CatalogModel *models = NULL; size_t nm = 0, sel_idx = 0;
    list_all_models(&s->cfg, s->provider, &models, &nm);
    for (size_t i = 0; i < nm; i++) {
        char disp[192], hint[160], val[320]; display_model_id(&s->cfg, models[i].provider, models[i].id, "", disp, sizeof(disp));
        tui_format_model_hint(&s->cfg, &models[i], hint, sizeof(hint)); snprintf(val, sizeof(val), "%s%s:%s", val_prefix, models[i].provider, models[i].id);
        if (!strcmp(models[i].provider, s->provider) && !strcmp(models[i].id, s->model)) sel_idx = t->modal.n_items;
        tui_modal_add_item(&t->modal, disp, val, hint, false);
    }
    catalog_models_free(models, nm); return sel_idx;
}
static void open_bundled_doc(TuiState *t, const char *fn) {
    char exe[PATH_MAX] = "", rexe[PATH_MAX] = "", d1[PATH_MAX + 16] = "", d2[PATH_MAX + 32] = "", d3[PATH_MAX + 16] = "", p[PATH_MAX + 64];
    const char *dirs[4] = { t->s->tctx.cwd, NULL, NULL, NULL }; size_t nd = 1;
#ifdef __APPLE__
    uint32_t sz = (uint32_t)sizeof(exe); bool has_exe = (_NSGetExecutablePath(exe, &sz) == 0);
#else
    ssize_t rl = readlink("/proc/self/exe", exe, sizeof(exe) - 1); bool has_exe = (rl > 0); if (rl > 0) exe[rl] = '\0';
#endif
    if (has_exe) {
        if (!realpath(exe, rexe)) snprintf(rexe, sizeof(rexe), "%s", exe);
        char *sl = strrchr(rexe, '/');
        if (sl) { *sl = '\0'; snprintf(d1, sizeof(d1), "%s/..", rexe); snprintf(d2, sizeof(d2), "%s/../share/bscode", rexe); dirs[nd++] = d1; dirs[nd++] = d2; }
    }
    BsPaths bp; bs_paths_get(&bp); snprintf(d3, sizeof(d3), "%s/docs", bp.bs_home); dirs[nd++] = d3;
    Buf fb; buf_init(&fb); bool loaded = false;
    for (size_t i = 0; i < nd && !loaded; i++) { tui_join_cwd(p, sizeof(p), dirs[i], fn); buf_clear(&fb); loaded = (read_file_buf(p, 256 * 1024, &fb) == 0 && fb.data && fb.len > 0); }
    if (!loaded && !strcmp(fn, "COMMANDS.md")) { buf_free(&fb); tui_open_keyhelp(t, true); snprintf(t->modal.title, sizeof(t->modal.title), "%s", fn); return; }
    if (!loaded) {
        buf_clear(&fb);
        if (!strcmp(fn, "CHANGELOG.md")) buf_printf(&fb, "%s v%s Changelog\n\nv%s\n  - Consolidate modules, 2x core/TUI speedups, 250K hybrid compaction, chat_search tool\n\nv2.2.0\n  - Background jobs (/bg, Ctrl+B), expanded thinking (Ctrl+E), queue edit/cancel\n", BS_NAME, BS_VERSION, BS_VERSION);
        else buf_printf(&fb, "%s v%s\nRun %s --help for CLI usage or /help for commands.\n", BS_NAME, BS_VERSION, BS_COMMAND);
    }
    tui_open_text_modal(t, fn, fb.data ? fb.data : BS_NAME " v" BS_VERSION "\n"); buf_free(&fb);
}
static bool parse_1based_idx(const char *s, size_t max_n, size_t *out_idx) {
    if (!s) return false;
    while (*s == ' ' || *s == '\t') s++;
    char *ep = NULL; long v = *s ? strtol(s, &ep, 10) : 0; if (!*s || ep == s) return false;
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
        char mlbl[260], blbl[260]; tui_format_model_label(&s->cfg, s->provider, s->effective_model[0] ? s->effective_model : s->model, s->variant, mlbl, sizeof(mlbl)); tui_format_model_label(&s->cfg, s->provider, s->model, s->variant, blbl, sizeof(blbl)); ttl = "Session info";
        buf_printf(&b, "id: %s\nfolder: %s\nfile: %s\nmodel: %s\nbase_model: %s\nlora: %s\nharness: %s\ntransport: %s\nmode: %s\nturns: %zu\ntokens: %llu in \xc2\xb7 %llu out\n",
                   s->session_id, s->tctx.cwd, s->session_file, mlbl, blbl, s->active_lora[0] ? s->active_lora : "none", s->harness[0] ? s->harness : "native", s->transport[0] ? s->transport : "direct", mode_id_name(s->tctx.mode),
                   s->turns, (unsigned long long)s->total_in, (unsigned long long)s->total_out);
    } else if (!strcmp(cmd, "/usage")) { ttl = "Usage"; if (session_usage_report(s->session_id, s->tctx.cwd, -1, false, &b) != 0) buf_printf(&b, "totals: %llu prompt \xc2\xb7 %llu completion\n", (unsigned long long)s->total_in, (unsigned long long)s->total_out); }
    else if (!strcmp(cmd, "/mcps")) { ttl = "MCP servers"; if (!s->cfg.n_mcp_servers) buf_puts(&b, "none\n"); for (size_t i = 0; i < s->cfg.n_mcp_servers; i++) buf_printf(&b, "%s %-18s %s\n", s->cfg.mcp_servers[i].enabled ? "*" : "o", s->cfg.mcp_servers[i].name, s->cfg.mcp_servers[i].url ? s->cfg.mcp_servers[i].url : (s->cfg.mcp_servers[i].command ? s->cfg.mcp_servers[i].command : "")); }
    else if (!strcmp(cmd, "/peers")) { ttl = "Peers"; peers_status_summary(&s->cfg, &b); if (!b.len) buf_puts(&b, "no peers configured\n"); }
    else if (!strcmp(cmd, "/sync")) { ttl = "Sync"; bool pl = tui_strip_flag(arg, "--pull"), ps = tui_strip_flag(arg, "--push"), cw = tui_strip_flag(arg, "--cwd"); if (!pl && !ps) pl = ps = true; peers_sync(&s->cfg, *arg ? arg : NULL, pl, ps, cw ? s->tctx.cwd : NULL, !cw, 30, false, false, false, &b); if (!b.len) buf_puts(&b, "done\n"); }
    else if (!strcmp(cmd, "/doctor")) {
        ttl = "Doctor"; char *k = get_api_key(&s->cfg, s->provider);
        buf_printf(&b, "[%c] sandbox: %s\n[%c] tool_network: %s\n[%c] %s key: %s\n[x] harness: %s\nfull: %s doctor\n", s->tctx.sandbox != SANDBOX_DANGER_FULL_ACCESS ? 'x' : '!', sandbox_preset_name(s->tctx.sandbox), !s->cfg.tool_network ? 'x' : '!', s->cfg.tool_network ? "ALLOWED" : "blocked", k ? 'x' : '!', s->provider, k ? "configured" : "missing", s->harness[0] ? s->harness : "native", BS_COMMAND);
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
        buf_printf(&b, "model calls: %s (%s)\ntelemetry: none\nshell: %s\nkeys: %s\nsessions: %s\n", s->provider, base, s->cfg.tool_network ? "network allowed" : "sandboxed", bp.keys_file, bp.sessions_dir);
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
        else { tui_open_yesno(t, ACT_MODE, "Enable always-approve?", "Disables sandbox and approvals.", "Stay in current mode", "cancel", "Enable always-approve", "always-approve"); snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user"); }
    } else if (!strcmp(cmd, "/mode")) {
        bool so = tui_strip_flag(arg, "--session");
        if (*arg) tui_set_cfg(t, "permission_mode", arg, !so, false, NULL);
        else {
            tui_open_picker(t, ACT_MODE, so ? "Permission mode (this session)" : "Permission mode", NULL, false); snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            static const char *const ms[5][2] = {{"ask","asks before edits"},{"plan","read-only"},{"auto","workspace-write"},{"dont-ask","declines asks"},{"always-approve","no sandbox"}};
            for (int i = 0; i < 5; i++) if (s->cfg.plan_mode || strcmp(ms[i][0], "plan") != 0) tui_modal_add_item(&t->modal, ms[i][0], ms[i][0], ms[i][1], false);
        }
    } else if (!strcmp(cmd, "/subagent-view")) { if (t->n_subagents > 0) tui_subagent_open_latest(t); else tui_add_notice(t, "no subagents in this session", 1); }
    else if (!strcmp(cmd, "/model")) {
        bool so = tui_strip_flag(arg, "--session");
        if (*arg) tui_set_cfg(t, "default_model", arg, !so, false, NULL);
        else {
            char ttl[128]; snprintf(ttl, sizeof(ttl), "Choose model%s", so ? " (this session)" : "");
            tui_open_picker(t, ACT_MODEL, ttl, NULL, false); t->modal.searchable = true; snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            size_t sel_idx = populate_model_picker(t, "");
            tui_modal_add_item(&t->modal, "Other model id...", "__custom_model", "enter any provider:model id", false); t->modal.pick_idx = sel_idx;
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
            char disp[192], lv[8][16], body[320]; size_t nl = model_reasoning_levels(&s->cfg, s->provider, s->model, lv, 8);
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
        bool is_tot = (!strncasecmp(arg, "total", 5) && (arg[5] == ' ' || arg[5] == '\t' || !arg[5]));
        char *val_p = is_tot ? arg + 5 : arg; while (*val_p == ' ' || *val_p == '\t') val_p++;
        if (so && pr) tui_add_notice(t, "use either --session or --project", 1);
        else if (!*val_p) {
            char m[256]; size_t act_g = bs_agent_slot_active_count(s->cfg.max_total_agents);
            snprintf(m, sizeof(m), "per-chat (max_agents) = %zu%s \xc2\xb7 global bscode (max_total_agents) = %zu (active %zu) \xc2\xb7 usage: /max-agents [total] <n|off>",
                     s->cfg.max_agents, s->cfg.max_agents == 0 ? " (off)" : s->cfg.max_agents == 1 ? " (solo)" : "", s->cfg.max_total_agents, act_g);
            tui_add_notice(t, m, 0);
        } else tui_set_cfg(t, is_tot ? "max_total_agents" : "max_agents", (!strcasecmp(val_p, "off") || !strcasecmp(val_p, "default") || !strcasecmp(val_p, "none")) ? "0" : val_p, !so && !pr, pr, NULL);
    } else if (!strcmp(cmd, "/max-total-agents")) {
        if (!*arg) tui_open_input_modal(t, ACT_MAX_TOTAL_AGENTS, "Max total agents (mac/local)", "Concurrent cap for mac/local models (default 20; cloud/OpenRouter excluded).", "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
        else tui_set_cfg(t, "max_total_agents", (!strcasecmp(arg, "off") || !strcasecmp(arg, "unlimited") || !strcasecmp(arg, "none")) ? "0" : arg, true, false, NULL);
    } else if (!strcmp(cmd, "/remote")) {
        if (*arg) tui_set_cfg(t, "remote_host", (!strcasecmp(arg, "local") || !strcasecmp(arg, "off") || !strcasecmp(arg, "none")) ? "" : arg, true, false, NULL);
        else {
            char eh[128], ch[128]; tui_host_names(&s->cfg, eh, ch);
            const char *cur = (s->cfg.remote_host && *s->cfg.remote_host) ? s->cfg.remote_host : ch;
            bool is_rem = eh[0] && ch[0] && strcasecmp(eh, ch) != 0, ch_seen = !is_rem;
            tui_open_picker(t, ACT_REMOTE, "Execution host", "Choose which computer executes bscode (applied on next launch)", false);
            if (eh[0]) tui_modal_add_item(&t->modal, eh, eh, is_rem ? (*cur && !strcasecmp(cur, eh) ? "* active \xc2\xb7 remote (running here)" : "remote (running here)") : (*cur && !strcasecmp(cur, eh) ? "* active \xc2\xb7 local (this computer)" : "local (this computer)"), false);
            for (size_t i = 0; i < s->cfg.n_peers; i++) { const PeerConfig *p = &s->cfg.peers[i]; if (eh[0] && !strcasecmp(p->name, eh)) continue; bool is_cl = ch[0] && !strcasecmp(p->name, ch); if (is_cl) ch_seen = true; char hi[160]; snprintf(hi, sizeof(hi), "%s%s", (*cur && !strcasecmp(cur, p->name)) ? "* active \xc2\xb7 " : "", is_cl ? "local (this computer)" : (p->peerd_url ? p->peerd_url : (p->ssh ? p->ssh : "peer"))); tui_modal_add_item(&t->modal, p->name, p->name, hi, false); }
            if (!ch_seen && ch[0]) { char hi[96]; snprintf(hi, sizeof(hi), "%slocal (this computer)", (*cur && !strcasecmp(cur, ch)) ? "* active \xc2\xb7 " : ""); tui_modal_add_item(&t->modal, ch, ch, hi, false); }
            tui_modal_add_item(&t->modal, "+ Custom SSH host...", "__remote_custom", "enter SSH alias or user@host", false);
        }
    } else if (!strcmp(cmd, "/resume")) {
        SessionMeta *it = NULL; size_t n = 0; bool fb = false; session_list(s->tctx.cwd, false, 40, &it, &n);
        if (!n) { session_list(NULL, true, 40, &it, &n); fb = (n > 0); }
        tui_open_picker(t, ACT_RESUME, "Resume session", fb ? "No chats in this folder \xc2\xb7 showing all folders" : NULL, false); t->modal.searchable = (n > 0);
        if (!n) tui_modal_add_item(&t->modal, "(no saved sessions)", "", "", false);
        else for (size_t i = 0; i < n; i++) add_session_item(&t->modal, &it[i], fb);
        free(it);
    } else if (!strcmp(cmd, "/harness")) tui_exec_harness_cmd(t, arg); else if (!strcmp(cmd, "/lora")) tui_exec_lora_cmd(t, arg); else if (!strcmp(cmd, "/reasoning")) tui_exec_reasoning_cmd(t, arg); else if (!strcmp(cmd, "/dashboard")) tui_toggle_dashboard(t);
    else if (!strcmp(cmd, "/new")) tui_park_and_new_session(t, "new session");
    else if (!strcmp(cmd, "/rewind")) { if (!reject_busy(t)) tui_reset_fresh_session(t, "rewound to fresh chat (saved log preserved)"); }
    else if (!strcmp(cmd, "/compact")) { if (!reject_busy(t)) tui_add_notice(t, agent_compact(s) == 0 ? "compacted conversation" : "compact failed", 0); }
    else if (!strcmp(cmd, "/copy")) {
        long n = 1, seen = 0; const char *file = NULL; char *p = strpbrk(arg, " \t");
        if (*arg) { if (p) { *p++ = '\0'; trim_ascii(p); } char *ep = NULL; long v = strtol(arg, &ep, 10); if (ep != arg && *ep == '\0' && v >= 1) { n = v; file = (p && *p) ? p : NULL; } else file = arg; }
        const char *ans = NULL; for (size_t i = t->n_entries; i > 0; i--) if (t->entries[i - 1].kind == ENT_ASST && t->entries[i - 1].text.len > 0 && ++seen == n) { ans = t->entries[i - 1].text.data; break; }
        if (!ans) tui_add_notice(t, "no assistant response to copy yet", 1);
        else if (file && *file) { char fp[PATH_MAX]; tui_join_cwd(fp, sizeof(fp), s->tctx.cwd, file); tui_add_notice(t, write_atomic(fp, ans, strlen(ans), 0644) == 0 ? "wrote response" : "write failed", 0); }
        else { tui_copy_to_clipboard(ans, strlen(ans)); tui_add_notice(t, "copied to clipboard", 0); }
    } else if (!strcmp(cmd, "/export")) {
        Buf md; buf_init(&md); if (session_export(s->session_id, s->tctx.cwd, false, &md) != 0) for (size_t i = 0; i < t->n_entries; i++) buf_printf(&md, "%s\n\n", t->entries[i].text.data ? t->entries[i].text.data : "");
        char outp[PATH_MAX], df[64]; snprintf(df, sizeof(df), "%s-session.md", BS_COMMAND); tui_join_cwd(outp, sizeof(outp), s->tctx.cwd, *arg ? arg : df);
        tui_add_notice(t, write_atomic(outp, md.data ? md.data : "", md.len, 0644) == 0 ? "exported transcript" : "export failed", 0); buf_free(&md);
    } else if (!strcmp(cmd, "/recap")) tui_start_turn(t, "Give a short recap of this session so far: goal, what was done, what is still open, and the next step. Do not run tools.", NULL, 0);
    else if (!strcmp(cmd, "/rename")) { if (!*arg) tui_open_input_modal(t, ACT_RENAME, "Rename session", NULL, "Enter saves \xc2\xb7 Esc cancels", false, s->session_id); else tui_add_notice(t, session_rename(s->session_id, arg) == 0 ? "session renamed" : "rename failed", 0); }
    else if (!strcmp(cmd, "/delete")) { if (!reject_busy(t)) tui_open_yesno(t, ACT_DELETE, "Delete current session?", NULL, "Keep it", "no", "Delete and start fresh", "yes"); }
    else if (!strcmp(cmd, "/login")) tui_open_input_modal(t, ACT_LOGIN, "API key", "Saved with mode 0600.", "paste key and press Enter \xc2\xb7 Esc cancels", true, s->provider);
    else if (!strcmp(cmd, "/logout")) tui_open_yesno(t, ACT_LOGOUT, "Remove stored API key?", NULL, "Keep key", "no", "Remove key", "yes");
    else if (!strcmp(cmd, "/view-plan")) { if (!s->tctx.todos_json || !*s->tctx.todos_json) tui_add_notice(t, "no plan yet", 1); else tui_open_text_modal(t, "Plan", s->tctx.todos_json); }
    else if (!strcmp(cmd, "/image")) {
        if (!strcmp(arg, "clear")) { tui_clear_imgs(t); tui_add_notice(t, "attachments cleared", 0); }
        else if (!strcmp(arg, "paste")) tui_attach_clipboard_or_text(t);
        else if (!*arg) tui_add_notice(t, "pass an image or PDF path: /image <path>, /pdf <path>, /image paste, or drag/paste a file", 0);
        else {
            ImageAttachment att; char ie[128] = "", full[PATH_MAX]; tui_clean_path_token(arg, strlen(arg), s->tctx.cwd, full, sizeof(full));
            if (load_image_attachment(full, &att, ie, sizeof(ie)) == 0) {
                ImageAttachment *np = (ImageAttachment *)realloc(t->pending_imgs, (t->n_pending_imgs + 1) * sizeof(ImageAttachment));
                if (np) { t->pending_imgs = np; t->pending_imgs[t->n_pending_imgs++] = att; tui_add_notice(t, !strcmp(att.mime, "application/pdf") ? "attached PDF" : "attached image", 0); }
                else { image_attachment_free(&att); tui_add_notice(t, "attachment load failed", 1); }
            } else tui_add_notice(t, ie[0] ? ie : "attachment load failed", 1);
        }
    } else if (!strcmp(cmd, "/fullscreen") || !strcmp(cmd, "/minimal")) { t->screen_minimal = !strcmp(cmd, "/minimal"); tui_add_notice(t, t->screen_minimal ? "dashboard -> minimal" : "dashboard -> fullscreen", 0); }
    else if (!strcmp(cmd, "/mouse")) { bool nx = !strcmp(arg, "on") ? true : !strcmp(arg, "off") ? false : !t->mouse_on; t->mouse_on = nx; tui_write_all(STDOUT_FILENO, nx ? "\x1b[?1000h\x1b[?1002h\x1b[?1006h" : "\x1b[?1006l\x1b[?1002l\x1b[?1000l", 24); tui_add_notice(t, nx ? "mouse capture on" : "mouse capture off", 0); }
    else if (!strcmp(cmd, "/thinking")) tui_toggle_thinking(t);
    else if (!strcmp(cmd, "/queue")) {
        size_t qidx = 0;
        if (!*arg) { Buf qb; buf_init(&qb); if (!t->n_queue) buf_puts(&qb, "nothing queued\n"); for (size_t i = 0; i < t->n_queue; i++) buf_printf(&qb, "%3zu  %s\n", i + 1, t->queue[i]); tui_open_text_modal(t, "Queued prompts", qb.data ? qb.data : ""); buf_free(&qb); }
        else if (!strcmp(arg, "clear")) { str_list_free(t->queue, t->n_queue); t->queue = NULL; t->n_queue = 0; t->editing_queue_idx = -1; t->send_on_idle = -1; tui_queue_persist(t); tui_set_toast(t, "cleared queued prompts"); }
        else if (!strcmp(arg, "send") || !strcmp(arg, "run")) {
            if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 queued prompts send automatically when turn succeeds", 1);
            else if (!t->n_queue) tui_add_notice(t, "nothing queued", 1);
            else tui_queue_start_idx(t, 0);
        }
        else if (!strncmp(arg, "edit", 4) && (arg[4] == ' ' || arg[4] == '\t' || !arg[4])) { if (parse_1based_idx(arg + 4, t->n_queue, &qidx)) tui_begin_edit_queued(t, qidx); else tui_add_notice(t, "usage: /queue edit <N>", 1); }
        else if (!strncmp(arg, "cancel", 6) && (arg[6] == ' ' || arg[6] == '\t' || !arg[6])) { if (parse_1based_idx(arg + 6, t->n_queue, &qidx)) tui_cancel_queued(t, qidx); else tui_add_notice(t, "usage: /queue cancel <N>", 1); }
        else tui_add_notice(t, "usage: /queue [send|edit <N>|cancel <N>|clear]", 1);
    } else if (!strcmp(cmd, "/update")) { Buf b; buf_init(&b); update_check_notice(&s->cfg, &b); tui_add_notice(t, b.len ? b.data : BS_NAME " v" BS_VERSION " is up to date", 0); buf_free(&b); }
    else if (!strcmp(cmd, "/quit")) t->running = false;
    else if (!strcmp(cmd, "/settings")) {
        tui_open_picker(t, ACT_SETTINGS, "Settings", "Select a setting to change or toggle", false);
        tui_modal_add_item(&t->modal, "mode", "__cmd:/mode", mode_id_name(s->tctx.mode), false);
        char mdisp[192], ma_b[32], mt_b[32], ma_h[64], mt_h[96]; display_model_id(&s->cfg, s->provider, s->model, s->variant, mdisp, sizeof(mdisp));
        snprintf(ma_h, sizeof(ma_h), "%s (per-chat)", fmt_max_agents(s->cfg.max_agents, ma_b, sizeof(ma_b)));
        snprintf(mt_h, sizeof(mt_h), "%s (mac/local \xc2\xb7 %zu active)", fmt_max_agents(s->cfg.max_total_agents, mt_b, sizeof(mt_b)), bs_agent_slot_active_count(s->cfg.max_total_agents));
        tui_modal_add_item(&t->modal, "model", "__cmd:/model", mdisp, false);
        tui_modal_add_item(&t->modal, "provider", "__cmd:/provider", s->provider, false); tui_modal_add_item(&t->modal, "harness", "__cmd:/harness", s->harness[0] ? s->harness : "native", false); tui_modal_add_item(&t->modal, "lora", "__cmd:/lora", s->active_lora[0] ? s->active_lora : "none", false);
        tui_modal_add_item(&t->modal, "effort", "__cmd:/effort", s->effort[0] ? s->effort : "default", false);
        tui_modal_add_item(&t->modal, "variant", "__cmd:/variant", s->variant[0] ? s->variant : "off", false);
        tui_modal_add_item(&t->modal, "max_agents", "__max_agents_input", ma_h, false);
        tui_modal_add_item(&t->modal, "max_total_agents", "__max_total_agents_input", mt_h, false);
        tui_modal_add_item(&t->modal, "remote_host", "__cmd:/remote", (s->cfg.remote_host && *s->cfg.remote_host) ? s->cfg.remote_host : "local", false);
        tui_modal_add_item(&t->modal, "network", s->cfg.tool_network ? "tool_network=false" : "tool_network=true", s->cfg.tool_network ? "allowed (toggle)" : "blocked (toggle)", false);
        tui_modal_add_item(&t->modal, "reasoning", "__cmd:/reasoning", harness_reasoning_name((uint8_t)tui_effective_reasoning(t)), false);
        tui_modal_add_item(&t->modal, "show full JSON", "__settings_json", "inspect all settings", false);
    } else if (!strcmp(cmd, "/release-notes") || !strcmp(cmd, "/docs") || !strcmp(cmd, "/about")) {
        const char *fn = !strcmp(cmd, "/release-notes") ? "CHANGELOG.md" : !strcmp(cmd, "/about") ? "CREDITS.md" :
            !strcasecmp(arg, "commands") ? "COMMANDS.md" : !strcasecmp(arg, "security") ? "SECURITY.md" :
            !strcasecmp(arg, "changelog") ? "CHANGELOG.md" : !strcasecmp(arg, "credits") ? "CREDITS.md" : !strcasecmp(arg, "harnesses") ? "HARNESSES.md" : !strcasecmp(arg, "readme") ? "README.md" : NULL;
        if (!strcmp(cmd, "/docs") && !*arg) tui_open_text_modal(t, "Bundled docs", "/docs readme\n/docs commands\n/docs harnesses\n/docs security\n/docs changelog\n/docs credits\n");
        else if (!fn) tui_add_notice(t, "unknown doc (readme, commands, harnesses, security, changelog, credits)", 1);
        else open_bundled_doc(t, fn);
    } else exec_info_cmd(t, cmd, arg);
    free(copy);
}
size_t tui_picker_filtered_indices(const Modal *m, size_t *out, size_t cap) {
    if (!m || !out || cap == 0) return 0;
    size_t n = 0; bool filt = m->searchable && m->input.len > 0;
    for (size_t i = 0; i < m->n_items && n < cap; i++) {
        const PickItem *it = &m->items[i];
        if (!it->group && (!filt || ((!it->value || strcmp(it->value, "__custom_model") != 0) && tui_tokens_match(it->label, it->hint, it->value, m->input.data)))) out[n++] = i;
    }
    return n;
}
void tui_exec_picker_selection(TuiState *t, ModalAct act, const char *act_arg, char *val) {
    if (!*val) return;
    bool so = !strcmp(act_arg, "session"), pr = !strcmp(act_arg, "project");
    if (act == ACT_MODE || act == ACT_CYCLE_ALWAYS) {
        if (!strcmp(val, "cancel")) { if (act == ACT_CYCLE_ALWAYS) tui_set_cfg(t, "permission_mode", "ask", !so, false, NULL); }
        else tui_set_cfg(t, "permission_mode", val, !so, false, NULL);
    } else if (act == ACT_MODEL) {
        if (!strcmp(val, "__custom_model")) tui_open_input_modal(t, ACT_MODEL_CUSTOM, "Custom model id", NULL, "provider:model or model id \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, act_arg);
        else tui_set_cfg(t, "default_model", val, !so, false, NULL);
    } else if (act == ACT_PROVIDER) tui_set_cfg(t, "provider", val, true, false, NULL); else if (act == ACT_HARNESS) tui_exec_harness_picker(t, act_arg, val); else if (act == ACT_LORA) tui_exec_lora_picker(t, act_arg, val); else if (act == ACT_REASONING) tui_exec_reasoning_picker(t, act_arg, val);
    else if (act == ACT_REMOTE) { if (!strcmp(val, "__remote_custom")) tui_open_input_modal(t, ACT_REMOTE_CUSTOM, "Remote execution host", "SSH host alias (e.g. serv1).", "host \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, ""); else tui_set_cfg(t, "remote_host", val, true, false, NULL); }
    else if (act == ACT_RESUME) tui_park_and_resume_session(t, val);
    else if (act == ACT_DASH && strcmp(val, "__dash_cur") != 0) {
        if (!strcmp(val, "__dash_new")) tui_park_and_new_session(t, NULL);
        else if (!strcmp(val, "__dash_resume")) tui_exec_slash_command(t, "/resume");
        else if (!strncmp(val, "__bg:", 5)) tui_switch_bg_chat(t, (size_t)strtoull(val + 5, NULL, 10));
        else tui_park_and_resume_session(t, val);
    } else if (act == ACT_DELETE && !strcmp(val, "yes")) {
        if (!reject_busy(t)) { session_delete(t->s->session_id, t->s->tctx.cwd); tui_reset_fresh_session(t, "deleted session"); }
    } else if (act == ACT_LOGOUT && !strcmp(val, "yes")) { remove_api_key(t->s->provider, false); tui_add_notice(t, "removed API key", 0); }
    else if (act == ACT_SETTINGS) {
        if (!strcmp(val, "__settings_json")) { Buf sb; buf_init(&sb); setting_show_all(&t->s->cfg, &sb); tui_open_text_modal(t, "Settings (JSON)", sb.data ? sb.data : "{}"); buf_free(&sb); }
        else if (!strcmp(val, "__max_agents_input")) tui_open_input_modal(t, ACT_MAX_AGENTS, "Max agents (per chat)", "Per-chat cap: 0/off = default (5), 1 = solo, >1 = max concurrent.", "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
        else if (!strcmp(val, "__max_total_agents_input")) tui_open_input_modal(t, ACT_MAX_TOTAL_AGENTS, "Max total agents (mac/local)", "Concurrent cap for mac/local models (default 20; cloud/OpenRouter excluded).", "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
        else if (!strncmp(val, "__cmd:", 6)) tui_exec_slash_command(t, val + 6);
        else { char *eq = strchr(val, '='); if (eq) { *eq = '\0'; tui_set_cfg(t, val, eq + 1, !so && !pr, pr, NULL); } }
    }
}
