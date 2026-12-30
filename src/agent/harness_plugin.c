#include "bs_agent.h"

#define PLUGIN_ABORT_MS   400
#define PLUGIN_COMPACT_MS 30000
#define PLUGIN_TEST_MS    5000

typedef struct { BsProc proc; bool started; char cfg_sig[65]; uint64_t next_turn_id; } PluginRt;

static const char k_starter_adapter[] =
    "#!/usr/bin/env python3\nimport json, sys\n\ndef emit(o):\n    sys.stdout.write(json.dumps(o) + \"\\n\"); sys.stdout.flush()\n\n"
    "def main():\n    cfg = {}\n    for raw in sys.stdin:\n        try:\n            m = json.loads(raw)\n        except ValueError:\n            continue\n"
    "        if not isinstance(m, dict): continue\n        tp = m.get(\"type\", \"\")\n"
    "        if tp == \"start\": cfg = dict(m); emit({\"type\": \"ready\", \"version\": 1})\n"
    "        elif tp == \"config\": cfg.update(m)\n"
    "        elif tp == \"turn\":\n            p = str(m.get(\"prompt\", \"\"))\n"
    "            if p == \"__bs_harness_probe__\":\n"
    "                emit({\"type\": \"thinking\", \"delta\": \"probing\"}); emit({\"type\": \"tool_start\", \"name\": \"probe\", \"args\": {}})\n"
    "                emit({\"type\": \"tool_end\", \"name\": \"probe\", \"output\": \"ok\", \"ok\": True}); emit({\"type\": \"delta\", \"text\": \"probe ok\"})\n"
    "                emit({\"type\": \"stats\", \"prompt_tokens\": 1, \"completion_tokens\": 1, \"cached_tokens\": 0, \"ttft_ms\": 1.0, \"total_ms\": 2.0})\n"
    "                emit({\"type\": \"done\", \"ok\": True})\n            else:\n"
    "                mdl = cfg.get(\"model\") or \"starter\"\n                emit({\"type\": \"thinking\", \"delta\": \"received prompt\"})\n"
    "                emit({\"type\": \"delta\", \"text\": f\"[{mdl}] echo: {p[:160]}\"})\n"
    "                emit({\"type\": \"stats\", \"prompt_tokens\": max(1, len(p) // 4), \"completion_tokens\": 8, \"cached_tokens\": 0, \"ttft_ms\": 1.0, \"total_ms\": 5.0})\n"
    "                emit({\"type\": \"done\", \"ok\": True})\n"
    "        elif tp == \"compact\": emit({\"type\": \"compact_done\", \"ok\": True})\n"
    "        elif tp == \"abort\": emit({\"type\": \"done\", \"ok\": False, \"error\": \"aborted\"})\n"
    "        elif tp == \"shutdown\": break\n\nif __name__ == \"__main__\": main()\n";

static bool valid_plugin_name(const char *s) {
    if (!s || !*s || s[0] == '.' || strlen(s) > 48) return false;
    for (size_t i = 0; s[i]; i++) { unsigned char c = (unsigned char)s[i]; if (!isalnum(c) && c != '.' && c != '_' && c != '-') return false; }
    return true;
}
static const char *norm_plugin_proto(const char *p) {
    if (!p || !*p || !strcmp(p, "bs-jsonl") || !strcmp(p, "jsonl") || !strcmp(p, "plugin")) return "bs-jsonl";
    return (!strcmp(p, "pi-rpc") || !strcmp(p, "codex-rpc") || !strcmp(p, "native")) ? p : NULL;
}
static int cmp_str_ptr(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }
static bool has_harness_ci(const BsConfig *cfg, const char *name) {
    if (name && !strcasecmp(name, "native")) return true;
    for (size_t i = 0; cfg && name && *name && i < cfg->n_harnesses; i++)
        if (cfg->harnesses[i].name && !strcasecmp(cfg->harnesses[i].name, name)) return true;
    return false;
}
static bool is_subagent_ev(const char *tp) {
    static const char *const k_ev[] = { "subagent_start", "subagent_thinking", "subagent_delta", "subagent_tool_start",
                                        "subagent_tool_end", "subagent_stats", "subagent_status", "subagent_end" };
    if (strncmp(tp, "subagent_", 9) != 0) return false;
    for (size_t i = 0; i < sizeof(k_ev) / sizeof(k_ev[0]); i++) if (!strcmp(tp, k_ev[i])) return true;
    return false;
}
static void free_plugin_hc(HarnessConfig *h) {
    free(h->name); free(h->description); free(h->protocol); free(h->command); str_list_free(h->args, h->n_args);
    free(h->ui_badge); free(h->ui_color); free(h->ui_reasoning); free(h->plugin_dir); free(h->lora);
    for (size_t i = 0; h->env && i < h->n_env; i++) { free((void *)h->env[i].name); free((void *)h->env[i].value); }
    free(h->env); memset(h, 0, sizeof(*h));
}
static void json_val_to_buf(const Json *v, Buf *out) {
    buf_clear(out); if (!v || v->kind == J_NULL) return;
    if (v->kind == J_STR && v->u.str.s) buf_push(out, v->u.str.s, v->u.str.len); else json_write(out, v);
}
static bool json_id_is_one(const Json *id_v) {
    return id_v && ((id_v->kind == J_NUM && id_v->u.num == 1.0) || (id_v->kind == J_STR && id_v->u.str.s && !strcmp(id_v->u.str.s, "1")));
}
static void parse_stats_obj(const Json *obj, uint64_t *in_t, uint64_t *out_t, uint64_t *cch_t, bool *saw_cch, double *ttft, double *dec_tps, bool *has_tps, double *tot_ms) {
    if (!obj || obj->kind != J_OBJ) return;
    int64_t vi = json_i64(obj, "prompt_tokens", -1), vo = json_i64(obj, "completion_tokens", -1), vc = json_i64(obj, "cached_tokens", -1);
    double df = json_num(obj, "ttft_ms", -1.0), dt = json_num(obj, "decode_tok_s", -1.0), de = json_num(obj, "total_ms", -1.0);
    if (vi >= 0) *in_t = (uint64_t)vi;
    if (vo >= 0) *out_t = (uint64_t)vo;
    if (vc >= 0) { *cch_t = (uint64_t)vc; if (saw_cch) *saw_cch = true; }
    if (df >= 0.0 && isfinite(df)) *ttft = df;
    if (dt > 0.0 && isfinite(dt)) { *dec_tps = dt; if (has_tps) *has_tps = true; }
    if (de >= 0.0 && isfinite(de)) *tot_ms = de;
}
static void apply_plugin_stats(AgentSession *s, uint64_t in_t, uint64_t out_t, uint64_t cch_t, bool saw_cch, double ttft, double dec_tps, bool has_tps, double tot_ms, bool commit) {
    if (saw_cch) s->last_stats.cached_tokens = cch_t;
    if (has_tps && dec_tps > 0.0 && isfinite(dec_tps)) s->last_stats.decode_tok_s = dec_tps;
    bs_harness_apply_usage(s, in_t, out_t, cch_t, ttft, tot_ms, commit);
    if (saw_cch) {
        s->last_stats.cached_tokens = cch_t;
        if (s->last_stats.prompt_tokens > 0) { double p = round(((double)cch_t / (double)s->last_stats.prompt_tokens) * 1000.0) / 10.0; s->last_stats.cache_hit_pct = p > 100.0 ? 100.0 : p; }
    }
    if (has_tps && dec_tps > 0.0 && isfinite(dec_tps)) { s->last_stats.decode_tok_s = dec_tps; s->last_stats.has_stats = true; }
}

/* ---------- 1. Color & Reasoning Helpers ---------- */
int harness_color_ci(const char *color, int fallback_ci) {
    if (!color || !*color) return fallback_ci;
    char b[32]; bs_cfg_lower_trim(color, b, sizeof(b));
    static const struct { const char *k; int ci; } map[] = { {"muted",C_BG_HL},{"gray",C_BG_HL},{"grey",C_BG_HL},{"cyan",C_CYAN},{"magenta",C_MAGENTA},{"purple",C_MAGENTA},{"blue",C_BLUE},{"green",C_GREEN},{"yellow",C_YELLOW},{"amber",C_YELLOW},{"teal",C_TEAL},{"orange",C_ORANGE},{"red",C_RED} };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (!strcmp(b, map[i].k)) return map[i].ci;
    return fallback_ci;
}
uint8_t harness_parse_reasoning(const char *s, bool allow_inherit, bool *ok) {
    if (ok) *ok = false;
    if (!s) return REASONING_COLLAPSED;
    char b[32]; bs_cfg_lower_trim(s, b, sizeof(b));
    if (!strcmp(b, "inherit") || !strcmp(b, "default")) { if (allow_inherit) { if (ok) *ok = true; return REASONING_INHERIT; } return REASONING_COLLAPSED; }
    static const struct { const char *k; uint8_t m; } map[] = { {"collapsed",REASONING_COLLAPSED},{"inline",REASONING_COLLAPSED},{"expanded",REASONING_EXPANDED},{"open",REASONING_EXPANDED},{"status",REASONING_STATUS},{"bar",REASONING_STATUS},{"strip",REASONING_STATUS},{"drawer",REASONING_DRAWER},{"panel",REASONING_DRAWER},{"pane",REASONING_DRAWER},{"hidden",REASONING_HIDDEN},{"off",REASONING_HIDDEN},{"hide",REASONING_HIDDEN},{"none",REASONING_HIDDEN} };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) if (!strcmp(b, map[i].k)) { if (ok) *ok = true; return map[i].m; }
    return REASONING_COLLAPSED;
}
const char *harness_reasoning_name(uint8_t mode) {
    static const char *const n[] = { "inherit", "collapsed", "expanded", "status", "drawer", "hidden" };
    return mode <= REASONING_HIDDEN ? n[mode] : "collapsed";
}

/* ---------- 2. Drop-in Plugin Auto-Discovery ($BS_HOME/harnesses/) ---------- */
void harness_discover_plugins(BsConfig *cfg) {
    if (!cfg) return;
    BsPaths bp; bs_paths_get(&bp); char root[PATH_MAX];
    if (!bs_path_join2(root, sizeof(root), bp.bs_home, "harnesses")) return;
    DIR *dir = opendir(root); if (!dir) return;
    char **ents = NULL; size_t n_ents = 0; struct dirent *de;
    while ((de = readdir(dir)) != NULL) {
        if (!valid_plugin_name(de->d_name)) continue;
        ents = (char **)realloc(ents, (n_ents + 1) * sizeof(char *)); if (!ents) abort();
        ents[n_ents++] = bs_strdup(de->d_name);
    }
    closedir(dir);
    if (n_ents > 1) qsort(ents, n_ents, sizeof(char *), cmp_str_ptr);
    Arena a; arena_init(&a, 4096);
    for (size_t ei = 0; ei < n_ents; ei++) {
        char pdir[PATH_MAX], pdir_norm[PATH_MAX], mpath[PATH_MAX]; struct stat st;
        if (!bs_path_join2(pdir, sizeof(pdir), root, ents[ei]) || !bs_path_join2(mpath, sizeof(mpath), pdir, "harness.json")) continue;
        if (stat(mpath, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        arena_reset(&a); Json *j = json_parse_file_obj(&a, mpath, 65536); if (!j) continue;
        const char *name = json_str(j, "name", ents[ei]); if (!name || !name[0]) name = ents[ei];
        if (!valid_plugin_name(name) || has_harness_ci(cfg, name)) continue;
        const char *proto = norm_plugin_proto(json_str(j, "protocol", "bs-jsonl")), *cmd = json_str(j, "command", NULL);
        if (!proto || (strcmp(proto, "native") != 0 && (!cmd || !*cmd))) continue;
        HarnessConfig hc = {0}; hc.name = bs_strdup(name); hc.protocol = bs_strdup(proto);
        if (cmd && *cmd) {
            if (strchr(cmd, '/') && cmd[0] != '/') {
                char joined[PATH_MAX], norm[PATH_MAX];
                if (!bs_path_join2(joined, sizeof(joined), pdir, cmd) || !realpath(pdir, pdir_norm) || !realpath(joined, norm)) { free_plugin_hc(&hc); continue; }
                size_t pl = strlen(pdir_norm);
                if (strncmp(norm, pdir_norm, pl) != 0 || (pl > 1 && norm[pl] != '/')) { free_plugin_hc(&hc); continue; }
                hc.command = bs_strdup(norm);
            } else hc.command = bs_strdup(cmd);
        }
        const char *desc = json_str(j, "description", NULL), *lr = json_str(j, "lora", json_str(j, "adapter", NULL));
        if (desc && *desc) hc.description = bs_strdup(desc);
        if (lr && *lr && strcasecmp(lr, "inherit") && bs_lora_valid(lr)) hc.lora = bs_strdup(lr);
        const Json *ja = json_get(j, "args"), *je = json_get(j, "env"), *ui = json_get(j, "ui");
        if (ja && ja->kind == J_ARR && ja->u.arr.len) {
            hc.args = (char **)calloc(ja->u.arr.len, sizeof(char *)); if (!hc.args) abort();
            for (size_t k = 0; k < ja->u.arr.len; k++) if (ja->u.arr.items[k]->kind == J_STR) hc.args[hc.n_args++] = bs_strdup(ja->u.arr.items[k]->u.str.s);
        }
        if (je && je->kind == J_OBJ && je->u.obj.len) {
            hc.env = (HttpHeader *)calloc(je->u.obj.len, sizeof(HttpHeader)); if (!hc.env) abort();
            for (size_t k = 0; k < je->u.obj.len; k++) if (je->u.obj.items[k].val->kind == J_STR) { hc.env[hc.n_env].name = bs_strdup(je->u.obj.items[k].key); hc.env[hc.n_env++].value = bs_strdup(je->u.obj.items[k].val->u.str.s); }
        }
        if (ui && ui->kind != J_OBJ) ui = NULL;
        const char *bg = ui ? json_str(ui, "badge", NULL) : NULL; if (!bg) bg = json_str(j, "badge", NULL);
        const char *cl = ui ? json_str(ui, "color", NULL) : NULL; if (!cl) cl = json_str(j, "color", NULL);
        const char *rs = ui ? json_str(ui, "reasoning", NULL) : NULL; if (!rs) rs = json_str(j, "reasoning", NULL);
        if (bg && *bg) hc.ui_badge = bs_strdup(bg);
        if (cl && *cl) hc.ui_color = bs_strdup(cl);
        if (rs && *rs) { bool rok = false; uint8_t rm = harness_parse_reasoning(rs, true, &rok); if (rok) hc.ui_reasoning = bs_strdup(harness_reasoning_name(rm)); }
        hc.plugin_dir = bs_strdup(pdir); hc.from_plugin_dir = true;
        HarnessConfig *grown = (HarnessConfig *)realloc(cfg->harnesses, (cfg->n_harnesses + 1) * sizeof(HarnessConfig)); if (!grown) abort();
        cfg->harnesses = grown; cfg->harnesses[cfg->n_harnesses++] = hc;
    }
    str_list_free(ents, n_ents); arena_free(&a);
}

/* ---------- 3. Universal bs-jsonl Protocol Driver ---------- */
static void build_cfg_json(Buf *b, const char *type, const AgentSession *s) {
    buf_clear(b); buf_puts(b, "{\"type\":"); bs_jstr(b, type);
    if (!strcmp(type, "start")) buf_puts(b, ",\"version\":1");
    buf_puts(b, ",\"cwd\":"); bs_jstr(b, s->tctx.cwd); buf_puts(b, ",\"session_id\":"); bs_jstr(b, s->session_id);
    const char *em = s->effective_model[0] ? s->effective_model : s->model;
    buf_puts(b, ",\"provider\":"); bs_jstr(b, s->provider); buf_puts(b, ",\"model\":"); bs_jstr(b, em);
    buf_puts(b, ",\"base_model\":"); bs_jstr(b, s->model); buf_puts(b, ",\"lora\":"); bs_jstr(b, s->active_lora);
    buf_puts(b, ",\"effort\":"); bs_jstr(b, s->effort); buf_puts(b, ",\"mode\":"); bs_jstr(b, mode_id_name(s->tctx.mode));
    buf_puts(b, ",\"sandbox\":"); bs_jstr(b, sandbox_preset_name(s->tctx.sandbox)); buf_puts(b, ",\"base_url\":"); bs_jstr(b, s->active_base_url);
    buf_push_c(b, '}');
}
static int plugin_sync_cfg(PluginRt *rt, const AgentSession *s, bool is_start) {
    Buf payload; buf_init(&payload); build_cfg_json(&payload, "config", s);
    char sig[65]; sha256_hex(payload.data, payload.len, sig); int rc = 0;
    if (is_start || strcmp(sig, rt->cfg_sig) != 0) {
        if (is_start) build_cfg_json(&payload, "start", s);
        rc = bs_proc_write_line(&rt->proc, payload.data, payload.len);
        if (rc == 0) snprintf(rt->cfg_sig, sizeof(rt->cfg_sig), "%s", sig);
    }
    buf_free(&payload); return rc;
}
static void plugin_shutdown(AgentSession *s) {
    if (!s || !s->harness_rt) return;
    PluginRt *rt = (PluginRt *)s->harness_rt;
    if (rt->started) { static const char k_sd[] = "{\"type\":\"shutdown\"}"; (void)bs_proc_write_line(&rt->proc, k_sd, sizeof(k_sd) - 1); bs_proc_close(&rt->proc, 250); rt->started = false; }
    free(rt); s->harness_rt = NULL;
}
static void plugin_on_config_change(AgentSession *s) {
    PluginRt *rt = s ? (PluginRt *)s->harness_rt : NULL;
    if (rt && rt->started) (void)plugin_sync_cfg(rt, s, false);
}
static int plugin_ensure_started(AgentSession *s, PluginRt **out_rt, char *err_buf, size_t err_cap) {
    PluginRt *rt = (PluginRt *)s->harness_rt;
    if (!rt) { rt = (PluginRt *)calloc(1, sizeof(*rt)); if (!rt) abort(); rt->proc.stdin_fd = rt->proc.stdout_fd = rt->proc.stderr_fd = -1; s->harness_rt = rt; }
    if (rt->started) { if (plugin_sync_cfg(rt, s, false) == 0) { *out_rt = rt; return 0; } bs_proc_close(&rt->proc, 200); rt->started = false; }
    const HarnessConfig *hc = harness_find(&s->cfg, s->harness); char bin[PATH_MAX] = "", hint[PATH_MAX] = "";
    if (!hc || !harness_resolve_cmd(hc, bin, sizeof(bin), hint, sizeof(hint)) || !bin[0]) { snprintf(err_buf, err_cap, "harness '%s' unavailable: %s", s->harness, hint[0] ? hint : "not found"); return -1; }
    char **argv = (char **)calloc(hc->n_args + 2, sizeof(char *)); if (!argv) abort();
    argv[0] = bin; for (size_t i = 0; i < hc->n_args; i++) argv[1 + i] = hc->args[i];
    char **envp = bs_harness_build_env(s, hc, "BS_HARNESS_PLUGIN_DIR", hc->plugin_dir);
    int sp = bs_proc_spawn(argv, envp, s->tctx.cwd[0] ? s->tctx.cwd : NULL, &rt->proc); free(argv); bs_free_env(envp);
    if (sp != 0) { snprintf(err_buf, err_cap, "failed to spawn %s: %s", bin, rt->proc.stderr_tail[0] ? rt->proc.stderr_tail : strerror(errno)); return -1; }
    rt->started = true;
    if (plugin_sync_cfg(rt, s, true) != 0) { bs_proc_format_err(&rt->proc, "plugin start write failed", err_buf, err_cap); bs_proc_close(&rt->proc, 200); rt->started = false; return -1; }
    *out_rt = rt; return 0;
}
static void plugin_handle_approve(AgentSession *s, PluginRt *rt, const Json *v) {
    ApprovalRequest req = { json_str(v, "tool", "tool"), json_str(v, "summary", ""), json_str(v, "detail", ""), json_bool(v, "network", false), json_bool(v, "escalation", false) };
    ApprovalDecision dec = (s->tctx.mode == MODE_ALWAYS_APPROVE) ? APPROVE_ONCE : (s->tctx.mode == MODE_DONT_ASK) ? APPROVE_DENY : s->tctx.approve_cb ? s->tctx.approve_cb(&req, s->tctx.approve_ctx) : APPROVE_DENY;
    if (dec == APPROVE_DENY) s->any_declined = true;
    const Json *id_v = json_get(v, "id"); Buf resp; buf_init(&resp);
    buf_puts(&resp, "{\"type\":\"approve_response\",\"id\":"); if (id_v) json_write(&resp, id_v); else buf_puts(&resp, "null");
    buf_puts(&resp, ",\"decision\":"); bs_jstr(&resp, dec == APPROVE_ALWAYS ? "always" : dec == APPROVE_ONCE ? "once" : "deny"); buf_push_c(&resp, '}');
    (void)bs_proc_write_line(&rt->proc, resp.data, resp.len); buf_free(&resp);
}
static int plugin_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code) {
    if (out_code) *out_code = LLM_OK;
    if (!s || !prompt) {
        if (out_code) *out_code = LLM_PROVIDER_ERROR;
        return -1;
    }
    if (bs_agent_is_cancelled(s)) { if (out_code) *out_code = LLM_INTERRUPTED; return -1; }
    bs_harness_cache_ui(s);
    char err_msg[512] = ""; PluginRt *rt = NULL;
    if (plugin_ensure_started(s, &rt, err_msg, sizeof(err_msg)) != 0) {
        snprintf(s->last_err, sizeof(s->last_err), "%s", err_msg); bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false);
        if (out_code) { *out_code = LLM_PROVIDER_ERROR; } return -1;
    }
    size_t turn_num = bs_harness_begin_turn(s, prompt); memset(&s->last_stats, 0, sizeof(s->last_stats));
    uint64_t turn_id = ++rt->next_turn_id, t_start = now_mono_ms(), t_first = 0, abort_dl = 0, s_in = 0, s_out = 0, s_cch = 0;
    double s_ttft = 0.0, s_tps = 0.0, s_tot = 0.0;
    bool saw_stats = false, saw_cch = false, has_tps = false, aborting = false, emitted_err = false, fi = true; int exit_rc = 0; LlmErrorCode code = LLM_OK;
    Buf cmd, line, final_b, think_b, tmp; buf_init(&cmd); buf_init(&line); buf_init(&final_b); buf_init(&think_b); buf_init(&tmp);
    buf_printf(&cmd, "{\"type\":\"turn\",\"id\":%llu,\"prompt\":", (unsigned long long)turn_id); bs_jstr(&cmd, prompt);
    for (size_t i = 0; imgs && i < n_imgs; i++) {
        if (!imgs[i].b64 || !imgs[i].b64[0]) continue;
        buf_puts(&cmd, fi ? ",\"images\":[" : ","); fi = false;
        buf_puts(&cmd, "{\"mime\":"); bs_jstr(&cmd, imgs[i].mime ? imgs[i].mime : "application/octet-stream");
        buf_puts(&cmd, ",\"data\":"); bs_jstr(&cmd, imgs[i].b64); buf_push_c(&cmd, '}');
    }
    buf_puts(&cmd, fi ? "}" : "]}"); Arena a; arena_init(&a, 8192);
    if (bs_proc_write_line(&rt->proc, cmd.data, cmd.len) != 0) {
        bs_proc_format_err(&rt->proc, "plugin exited unexpectedly", err_msg, sizeof(err_msg));
        plugin_shutdown(s); rt = NULL; exit_rc = -1; code = LLM_PROVIDER_ERROR; emitted_err = true; bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false);
    } else for (;;) {
        if (!aborting && bs_agent_is_cancelled(s)) { static const char k_ab[] = "{\"type\":\"abort\"}"; if (bs_proc_write_line(&rt->proc, k_ab, sizeof(k_ab) - 1) != 0) { plugin_shutdown(s); rt = NULL; exit_rc = -1; code = LLM_INTERRUPTED; snprintf(err_msg, sizeof(err_msg), "interrupted"); break; } aborting = true; abort_dl = now_mono_ms() + PLUGIN_ABORT_MS; }
        int wait_ms = 100;
        if (aborting) { uint64_t now = now_mono_ms(); if (now >= abort_dl) { plugin_shutdown(s); rt = NULL; exit_rc = -1; code = LLM_INTERRUPTED; snprintf(err_msg, sizeof(err_msg), "interrupted"); break; } if (abort_dl - now < (uint64_t)wait_ms) wait_ms = (int)(abort_dl - now); }
        int r = bs_proc_read_line(&rt->proc, wait_ms, aborting ? NULL : s->tctx.cancel_flag, &line);
        if (r < 0) { bs_proc_format_err(&rt->proc, "plugin exited unexpectedly", err_msg, sizeof(err_msg)); plugin_shutdown(s); rt = NULL; exit_rc = -1; code = LLM_PROVIDER_ERROR; emitted_err = true; bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false); break; }
        if (r == 0) continue;
        arena_reset(&a); Json *v = json_parse(&a, line.data, line.len, NULL, 0); if (!v || v->kind != J_OBJ) continue;
        const char *tp = json_str(v, "type", ""); if (!strcmp(tp, "ready")) continue;
        if (!strcmp(tp, "thinking") || !strcmp(tp, "reasoning")) {
            const char *txt = json_str(v, "delta", NULL); if (!txt || !*txt) txt = json_str(v, "text", "");
            if (txt && *txt) { buf_puts(&think_b, txt); bs_agent_emit_ev(s, "thinking", txt, NULL, NULL, true); }
        } else if (!strcmp(tp, "delta") || !strcmp(tp, "text")) {
            const char *txt = json_str(v, "text", NULL); if (!txt || !*txt) txt = json_str(v, "delta", "");
            if (txt && *txt) { if (!t_first) t_first = now_mono_ms(); if (out_final) buf_puts(out_final, txt); buf_puts(&final_b, txt); bs_agent_emit_ev(s, "delta", txt, NULL, NULL, true); }
        } else if (!strcmp(tp, "tool_start")) {
            const Json *av = json_get(v, "args"); if (av && av->kind != J_NULL) json_val_to_buf(av, &tmp); else { buf_clear(&tmp); buf_puts(&tmp, "{}"); }
            bs_agent_emit_ev(s, "tool_start", tmp.data ? tmp.data : "{}", json_str(v, "name", json_str(v, "tool", "tool")), NULL, true);
        } else if (!strcmp(tp, "tool_end")) {
            const Json *ov = json_get(v, "output"); if (!ov || ov->kind == J_NULL) ov = json_get(v, "text"); json_val_to_buf(ov, &tmp);
            bs_agent_emit_ev(s, "tool_end", tmp.data ? tmp.data : "", json_str(v, "name", json_str(v, "tool", "tool")), NULL, json_bool(v, "ok", true));
        } else if (is_subagent_ev(tp)) {
            LiveStats sst = {0}; const LiveStats *sp = NULL; const Json *so = json_get(v, "stats");
            if (!so || so->kind != J_OBJ) so = !strcmp(tp, "subagent_stats") ? v : NULL;
            if (so) {
                uint64_t si = 0, so_t = 0, sc = 0; double sf = 0.0, sd = 0.0, se = 0.0; bool scf = false, hdf = false;
                parse_stats_obj(so, &si, &so_t, &sc, &scf, &sf, &sd, &hdf, &se);
                if (si || so_t || sc || sf > 0.0 || sd > 0.0 || se > 0.0) {
                    sst.prompt_tokens = si; sst.completion_tokens = so_t; sst.cached_tokens = sc; sst.ttft_ms = sf; sst.decode_tok_s = sd; sst.total_ms = se;
                    if (si > 0) { double p = round(((double)sc / (double)si) * 1000.0) / 10.0; sst.cache_hit_pct = p > 100.0 ? 100.0 : p; }
                    sst.has_stats = true; sp = &sst;
                }
            }
            const char *sid = json_str(v, "id", json_str(v, "tool", "")), *stxt = NULL;
            if (!strcmp(tp, "subagent_start") || !strcmp(tp, "subagent_tool_start") || !strcmp(tp, "subagent_tool_end")) { buf_clear(&tmp); json_write(&tmp, v); stxt = tmp.data ? tmp.data : ""; }
            else { stxt = json_str(v, "delta", NULL); if (!stxt || !*stxt) stxt = json_str(v, "text", NULL); if (!stxt || !*stxt) stxt = json_str(v, "task", ""); }
            bs_agent_emit_ev(s, tp, stxt, sid, sp, json_bool(v, "ok", true));
        } else if (!strcmp(tp, "plan")) {
            const Json *todos = json_get(v, "todos"); if (todos && todos->kind == J_ARR) { buf_clear(&tmp); json_write(&tmp, todos); if (tmp.len <= 65536) { free(s->tctx.todos_json); s->tctx.todos_json = buf_take(&tmp, NULL); } }
        } else if (!strcmp(tp, "status")) { bs_agent_emit_ev(s, "status", json_str(v, "text", ""), NULL, NULL, true); }
        else if (!strcmp(tp, "stats")) { has_tps = false; s_tps = 0.0; parse_stats_obj(v, &s_in, &s_out, &s_cch, &saw_cch, &s_ttft, &s_tps, &has_tps, &s_tot); saw_stats = true; apply_plugin_stats(s, s_in, s_out, s_cch, saw_cch, s_ttft, s_tps, has_tps, s_tot, false); }
        else if (!strcmp(tp, "approve")) { plugin_handle_approve(s, rt, v); }
        else if (!strcmp(tp, "error")) { snprintf(err_msg, sizeof(err_msg), "%s", json_str(v, "message", json_str(v, "error", json_str(v, "text", "plugin error")))); emitted_err = true; bs_agent_emit_ev(s, "error", err_msg, NULL, NULL, false); }
        else if (!strcmp(tp, "done")) {
            const char *dtxt = json_str(v, "text", NULL);
            if (dtxt && *dtxt && final_b.len == 0) { if (!t_first) t_first = now_mono_ms(); if (out_final) buf_puts(out_final, dtxt); buf_puts(&final_b, dtxt); bs_agent_emit_ev(s, "delta", dtxt, NULL, NULL, true); }
            const Json *so = json_get(v, "stats"); if (so && so->kind == J_OBJ) { has_tps = false; s_tps = 0.0; parse_stats_obj(so, &s_in, &s_out, &s_cch, &saw_cch, &s_ttft, &s_tps, &has_tps, &s_tot); saw_stats = true; }
            if (aborting) { exit_rc = -1; code = LLM_INTERRUPTED; snprintf(err_msg, sizeof(err_msg), "interrupted"); }
            else if (!json_bool(v, "ok", true)) {
                const char *em = json_str(v, "error", json_str(v, "message", NULL));
                snprintf(err_msg, sizeof(err_msg), "%s", (em && *em) ? em : (err_msg[0] ? err_msg : "plugin turn failed")); exit_rc = -1; code = LLM_PROVIDER_ERROR;
            }
            break;
        }
    }
    if (exit_rc != 0 && code != LLM_INTERRUPTED && !emitted_err) bs_agent_emit_ev(s, "error", err_msg[0] ? err_msg : llm_error_code_str(code), NULL, NULL, false);
    if (saw_stats || t_first) {
        uint64_t now = now_mono_ms();
        apply_plugin_stats(s, s_in, s_out, s_cch, saw_cch, s_ttft > 0.0 ? s_ttft : (t_first > t_start ? (double)(t_first - t_start) : 0.0), s_tps, has_tps, s_tot > 0.0 ? s_tot : (now > t_start ? (double)(now - t_start) : 0.0), true);
    }
    const char *em = s->effective_model[0] ? s->effective_model : s->model;
    bs_harness_end_turn(s, turn_num, em[0] ? em : s->harness, final_b.data, think_b.data, exit_rc, code, err_msg);
    arena_free(&a); buf_free(&tmp); buf_free(&think_b); buf_free(&final_b); buf_free(&line); buf_free(&cmd);
    if (out_code) *out_code = code;
    return exit_rc;
}
static int plugin_compact(AgentSession *s) {
    if (!s) return -1;
    char err_msg[512] = ""; PluginRt *rt = NULL;
    if (plugin_ensure_started(s, &rt, err_msg, sizeof(err_msg)) != 0) return -1;
    static const char k_cp[] = "{\"type\":\"compact\"}";
    if (bs_proc_write_line(&rt->proc, k_cp, sizeof(k_cp) - 1) != 0) { plugin_shutdown(s); return -1; }
    uint64_t dl = now_mono_ms() + PLUGIN_COMPACT_MS; Buf line; buf_init(&line); Arena a; arena_init(&a, 4096); int res = -1; bool timed_out = false;
    for (;;) {
        uint64_t now = now_mono_ms(); if (now >= dl) { timed_out = true; break; }
        int r = bs_proc_read_line(&rt->proc, (int)(dl - now > 100 ? 100 : dl - now), s->tctx.cancel_flag, &line);
        if (r < 0) { plugin_shutdown(s); break; } if (r == 0) { if (bs_agent_is_cancelled(s)) { timed_out = true; break; } continue; }
        arena_reset(&a); Json *v = json_parse(&a, line.data, line.len, NULL, 0); if (!v || v->kind != J_OBJ) continue;
        const char *tp = json_str(v, "type", "");
        if (!strcmp(tp, "compact_done") || !strcmp(tp, "done")) { res = json_bool(v, "ok", true) ? 0 : -1; break; }
        if (!strcmp(tp, "error")) { snprintf(s->last_err, sizeof(s->last_err), "%s", json_str(v, "message", json_str(v, "error", "compact failed"))); bs_agent_emit_ev(s, "error", s->last_err, NULL, NULL, false); }
        else if (!strcmp(tp, "status")) bs_agent_emit_ev(s, "status", json_str(v, "text", ""), NULL, NULL, true);
    }
    if (timed_out) plugin_shutdown(s);
    arena_free(&a); buf_free(&line); return res;
}
const BsHarnessOps bs_harness_plugin_ops = { "bs-jsonl", HARNESS_PROTO_JSONL, plugin_run_turn, plugin_compact, plugin_on_config_change, plugin_shutdown };

/* ---------- 4. Scaffolder: bscode harness init ---------- */
int harness_init_cli(int argc, char **argv, const char *cwd) {
    (void)cwd;
    const char *name = NULL, *proto_raw = "bs-jsonl", *cmd_ovr = NULL, *badge = NULL, *color = NULL, *reason = NULL, *lora = NULL; bool force = false;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--force")) force = true;
        else if (!strcmp(argv[i], "--protocol") && i + 1 < argc) proto_raw = argv[++i];
        else if ((!strcmp(argv[i], "--cmd") || !strcmp(argv[i], "--command")) && i + 1 < argc) cmd_ovr = argv[++i];
        else if ((!strcmp(argv[i], "--lora") || !strcmp(argv[i], "--adapter")) && i + 1 < argc) lora = argv[++i];
        else if (!strcmp(argv[i], "--badge") && i + 1 < argc) badge = argv[++i];
        else if (!strcmp(argv[i], "--color") && i + 1 < argc) color = argv[++i];
        else if (!strcmp(argv[i], "--reasoning") && i + 1 < argc) reason = argv[++i];
        else if (!name && argv[i][0] != '-') name = argv[i];
        else { fprintf(stderr, "Usage: bscode harness init <name> [--protocol bs-jsonl|pi-rpc|codex-rpc] [--cmd <bin>] [--lora <adapter>] [--badge <txt>] [--color <c>] [--reasoning <mode>] [--force]\n"); return 2; }
    }
    if (!valid_plugin_name(name)) { fprintf(stderr, "bscode: invalid harness name (use [A-Za-z0-9._-], 1..48 chars)\n"); return 2; }
    if (lora && !bs_lora_valid(lora)) { fprintf(stderr, "bscode: invalid --lora %s\n", lora); return 2; }
    const char *proto = norm_plugin_proto(proto_raw), *reason_norm = NULL;
    if (!proto || !strcmp(proto, "native")) { fprintf(stderr, "bscode: invalid --protocol %s (bs-jsonl|pi-rpc|codex-rpc)\n", proto_raw); return 2; }
    if (reason) { bool rok = false; uint8_t rm = harness_parse_reasoning(reason, true, &rok); if (!rok) { fprintf(stderr, "bscode: invalid --reasoning %s\n", reason); return 2; } reason_norm = harness_reasoning_name(rm); }
    BsPaths bp; bs_paths_get(&bp); char root[PATH_MAX], pdir[PATH_MAX], mpath[PATH_MAX], apath[PATH_MAX]; struct stat st;
    if (!bs_path_join2(root, sizeof(root), bp.bs_home, "harnesses") || !bs_path_join2(pdir, sizeof(pdir), root, name) ||
        !bs_path_join2(mpath, sizeof(mpath), pdir, "harness.json") || !bs_path_join2(apath, sizeof(apath), pdir, "adapter.py")) { fprintf(stderr, "bscode: plugin path too long\n"); return 1; }
    if (!force && stat(mpath, &st) == 0) { fprintf(stderr, "bscode: %s already exists (use --force to overwrite)\n", mpath); return 1; }
    if (ensure_dir_p(pdir, 0755) != 0) { fprintf(stderr, "bscode: cannot create %s: %s\n", pdir, strerror(errno)); return 1; }
    Arena a; arena_init(&a, 2048); Json *m = json_new_obj(&a), *args = json_new_arr(&a);
    char desc[160]; snprintf(desc, sizeof(desc), "Custom %s harness plugin (%s)", proto, name);
    const char *cmd = (cmd_ovr && *cmd_ovr) ? cmd_ovr : !strcmp(proto, "pi-rpc") ? "pi" : !strcmp(proto, "codex-rpc") ? "codex" : "./adapter.py";
    json_obj_set(&a, m, "name", json_new_str(&a, name)); json_obj_set(&a, m, "description", json_new_str(&a, desc));
    json_obj_set(&a, m, "protocol", json_new_str(&a, proto)); json_obj_set(&a, m, "command", json_new_str(&a, cmd));
    if (!strcmp(proto, "pi-rpc")) { json_arr_push(&a, args, json_new_str(&a, "--mode")); json_arr_push(&a, args, json_new_str(&a, "rpc")); }
    else if (!strcmp(proto, "codex-rpc")) { json_arr_push(&a, args, json_new_str(&a, "app-server")); json_arr_push(&a, args, json_new_str(&a, "--listen")); json_arr_push(&a, args, json_new_str(&a, "stdio://")); }
    json_obj_set(&a, m, "args", args);
    if (lora && *lora && strcasecmp(lora, "inherit")) json_obj_set(&a, m, "lora", json_new_str(&a, lora));
    if (badge || color || reason_norm) {
        Json *ui = json_new_obj(&a);
        if (badge && *badge) json_obj_set(&a, ui, "badge", json_new_str(&a, badge));
        if (color && *color) json_obj_set(&a, ui, "color", json_new_str(&a, color));
        if (reason_norm) json_obj_set(&a, ui, "reasoning", json_new_str(&a, reason_norm));
        json_obj_set(&a, m, "ui", ui);
    }
    int rc = bs_cfg_write_json_file(mpath, m, 0600); arena_free(&a);
    if (rc != 0) { fprintf(stderr, "bscode: failed writing %s\n", mpath); return 1; }
    if (!strcmp(proto, "bs-jsonl") && (!cmd_ovr || !*cmd_ovr)) {
        if (write_atomic(apath, k_starter_adapter, sizeof(k_starter_adapter) - 1, 0755) != 0) { fprintf(stderr, "bscode: failed writing %s\n", apath); return 1; }
        (void)chmod(apath, 0755);
    }
    printf("created %s\nnext: bscode harness test %s\n      bscode --harness %s\n", mpath, name, name); return 0;
}

/* ---------- 5. Live Protocol Verifier: bscode harness test ---------- */
static void push_cap(Buf *b, bool *first, const char *cap) { if (!*first) buf_push_c(b, ','); *first = false; bs_jstr(b, cap); }
int harness_test_cli(int argc, char **argv, const char *cwd) {
    const char *name = NULL; bool as_json = false;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) as_json = true; else if (!name && argv[i][0] != '-') name = argv[i];
        else { fprintf(stderr, "Usage: bscode harness test <name> [--json]\n"); return 2; }
    }
    if (!name) { fprintf(stderr, "Usage: bscode harness test <name> [--json]\n"); return 2; }
    BsConfig cfg; config_load(&cfg, cwd, true);
    const HarnessConfig *hc = harness_find(&cfg, name);
    if (!hc) { fprintf(stderr, "bscode: unknown harness %s\n", name); config_free(&cfg); return 2; }
    uint64_t t0 = now_mono_ms(), dl = t0 + PLUGIN_TEST_MS;
    bool ok = false, saw_ready = false, saw_think = false, saw_delta = false, saw_tool = false, saw_stats = false, saw_done = false, done_ok = true, cap_first = true;
    char detail[512] = "", bin[PATH_MAX] = "", hint[PATH_MAX] = "";
    const char *raw_p = (hc->protocol && *hc->protocol) ? hc->protocol : "native", *proto = norm_plugin_proto(raw_p); if (!proto) proto = raw_p;
    Buf caps_j; buf_init(&caps_j);
    if (!strcmp(proto, "native")) {
        ok = (harness_ops_for(&cfg, hc->name) == &bs_harness_native_ops); snprintf(detail, sizeof(detail), "%s", ok ? "built-in" : "dispatch mismatch");
        if (ok) { static const char *const nc[] = { "thinking", "delta", "tool", "stats", "compact" }; for (size_t i = 0; i < 5; i++) push_cap(&caps_j, &cap_first, nc[i]); }
    } else if (!harness_resolve_cmd(hc, bin, sizeof(bin), hint, sizeof(hint)) || !bin[0]) {
        snprintf(detail, sizeof(detail), "%.511s", hint[0] ? hint : "binary not found");
    } else {
        BsProc proc = {0}; proc.stdin_fd = proc.stdout_fd = proc.stderr_fd = -1; char ext[PATH_MAX] = "", **av = NULL;
        if ((!hc->builtin && hc->n_args > 0) || (strcmp(proto, "pi-rpc") != 0 && strcmp(proto, "codex-rpc") != 0)) {
            av = (char **)calloc(hc->n_args + 2, sizeof(char *)); if (!av) abort();
            av[0] = bin; for (size_t i = 0; i < hc->n_args; i++) av[1 + i] = hc->args[i];
        } else if (!strcmp(proto, "pi-rpc")) {
            size_t bl = strlen(bin), na = 0; bool is_oppi = !strcmp(bin, "oppi") || (bl >= 5 && !strcmp(bin + bl - 5, "/oppi"));
            av = (char **)calloc(7, sizeof(char *)); if (!av) abort();
            av[na++] = bin; av[na++] = "--mode"; av[na++] = "rpc"; av[na++] = "--no-session";
            if (hc->builtin && hc->name && !strcmp(hc->name, "oppi") && !is_oppi && harness_resolve_oppi_ext(ext, sizeof(ext)) && ext[0]) { av[na++] = "-e"; av[na++] = ext; }
        } else {
            av = (char **)calloc(5, sizeof(char *)); if (!av) abort();
            av[0] = bin; av[1] = "app-server"; av[2] = "--listen"; av[3] = "stdio://";
        }
        char **envp = bs_harness_build_env(NULL, hc, "BS_HARNESS_PLUGIN_DIR", hc->plugin_dir);
        int sp = bs_proc_spawn(av, envp, (cwd && *cwd) ? cwd : NULL, &proc); free(av); bs_free_env(envp);
        if (sp != 0) snprintf(detail, sizeof(detail), "spawn failed: %.497s", proc.stderr_tail[0] ? proc.stderr_tail : strerror(errno));
        else {
            Buf req, line; buf_init(&req); buf_init(&line); Arena a; arena_init(&a, 4096); int wrc = 0;
            if (!strcmp(proto, "pi-rpc")) { static const char k_gs[] = "{\"type\":\"get_state\"}"; wrc = bs_proc_write_line(&proc, k_gs, sizeof(k_gs) - 1); }
            else if (!strcmp(proto, "codex-rpc")) { static const char k_ci[] = "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"clientInfo\":{\"name\":\"bscode-test\",\"version\":\"1.0\"},\"capabilities\":{}}}"; wrc = bs_proc_write_line(&proc, k_ci, sizeof(k_ci) - 1); }
            else {
                char prov[64], base_m[160], eff_m[192]; split_model_target(cfg.model, cfg.provider, prov, sizeof(prov), base_m, sizeof(base_m));
                const char *rl = bs_harness_resolve_lora_cfg(&cfg, hc->name, cfg.lora_override), *al = (!*rl || !strcasecmp(rl, "none") || !strcasecmp(rl, "off")) ? "" : rl;
                bs_model_with_lora(&cfg, prov, base_m, rl, eff_m, sizeof(eff_m));
                buf_puts(&req, "{\"type\":\"start\",\"version\":1,\"cwd\":"); bs_jstr(&req, cwd ? cwd : "");
                buf_puts(&req, ",\"provider\":"); bs_jstr(&req, prov);
                buf_puts(&req, ",\"model\":"); bs_jstr(&req, eff_m);
                buf_puts(&req, ",\"base_model\":"); bs_jstr(&req, base_m);
                buf_puts(&req, ",\"lora\":"); bs_jstr(&req, al); buf_push_c(&req, '}');
                wrc = bs_proc_write_line(&proc, req.data, req.len);
                if (wrc == 0) { static const char k_pr[] = "{\"type\":\"turn\",\"id\":1,\"prompt\":\"__bs_harness_probe__\"}"; wrc = bs_proc_write_line(&proc, k_pr, sizeof(k_pr) - 1); }
            }
            if (wrc != 0) bs_proc_format_err(&proc, "write failed", detail, sizeof(detail));
            else for (;;) {
                uint64_t now = now_mono_ms(); if (now >= dl) { snprintf(detail, sizeof(detail), "timeout waiting for response"); break; }
                int r = bs_proc_read_line(&proc, (int)(dl - now > 100 ? 100 : dl - now), NULL, &line);
                if (r < 0) { bs_proc_format_err(&proc, "exited before completion", detail, sizeof(detail)); break; }
                if (r == 0 || !line.len || line.data[0] != '{') continue;
                arena_reset(&a); Json *v = json_parse(&a, line.data, line.len, NULL, 0); if (!v || v->kind != J_OBJ) continue;
                if (!strcmp(proto, "pi-rpc")) {
                    if (strcmp(json_str(v, "type", ""), "response") != 0) continue;
                    ok = json_bool(v, "success", false); snprintf(detail, sizeof(detail), "%s", ok ? "get_state ok" : json_str(v, "error", "get_state failed"));
                    if (ok) push_cap(&caps_j, &cap_first, "rpc");
                    break;
                }
                if (!strcmp(proto, "codex-rpc")) {
                    if (!json_id_is_one(json_get(v, "id")) || json_get(v, "method")) continue;
                    ok = !json_get(v, "error"); snprintf(detail, sizeof(detail), "%s", ok ? "initialize ok" : "initialize error");
                    if (ok) push_cap(&caps_j, &cap_first, "jsonrpc");
                    break;
                }
                const char *tp = json_str(v, "type", "");
                if (!strcmp(tp, "ready")) saw_ready = true; else if (!strcmp(tp, "thinking") || !strcmp(tp, "reasoning")) saw_think = true;
                else if (!strcmp(tp, "delta") || !strcmp(tp, "text")) saw_delta = true; else if (!strcmp(tp, "tool_start") || !strcmp(tp, "tool_end")) saw_tool = true;
                else if (!strcmp(tp, "stats")) saw_stats = true;
                else if (!strcmp(tp, "error")) snprintf(detail, sizeof(detail), "%s", json_str(v, "message", json_str(v, "error", "plugin error")));
                else if (!strcmp(tp, "done")) { saw_done = true; done_ok = json_bool(v, "ok", true); if (!done_ok && !detail[0]) snprintf(detail, sizeof(detail), "%s", json_str(v, "error", json_str(v, "message", "done ok=false"))); break; }
            }
            if (!strcmp(proto, "bs-jsonl")) {
                static const char k_sd[] = "{\"type\":\"shutdown\"}"; (void)bs_proc_write_line(&proc, k_sd, sizeof(k_sd) - 1);
                if (saw_ready) push_cap(&caps_j, &cap_first, "ready");
                if (saw_think) push_cap(&caps_j, &cap_first, "thinking");
                if (saw_delta) push_cap(&caps_j, &cap_first, "delta");
                if (saw_tool) push_cap(&caps_j, &cap_first, "tool");
                if (saw_stats) push_cap(&caps_j, &cap_first, "stats");
                if (saw_done) push_cap(&caps_j, &cap_first, "done");
                ok = saw_done && !detail[0] && done_ok; if (ok) snprintf(detail, sizeof(detail), "probe ok");
            }
            bs_proc_close(&proc, 250); arena_free(&a); buf_free(&line); buf_free(&req);
        }
    }
    uint64_t lat = now_mono_ms() - t0;
    if (as_json) {
        Buf out; buf_init(&out);
        buf_puts(&out, "{\"name\":"); bs_jstr(&out, hc->name); buf_puts(&out, ",\"protocol\":"); bs_jstr(&out, proto);
        buf_printf(&out, ",\"ok\":%s,\"latency_ms\":%llu,\"capabilities\":[%s],\"detail\":", ok ? "true" : "false", (unsigned long long)lat, caps_j.data ? caps_j.data : "");
        bs_jstr(&out, detail); buf_puts(&out, "}\n"); fputs(out.data, stdout); buf_free(&out);
    } else printf("%s %s (%s) %llums %s\n", ok ? "PASS" : "FAIL", hc->name, proto, (unsigned long long)lat, detail);
    buf_free(&caps_j); config_free(&cfg); return ok ? 0 : 1;
}
