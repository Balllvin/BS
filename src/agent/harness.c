#include "bs_agent.h"

#define BS_PROC_RBUF_CAP 65536U
static const char *const k_pi_args[] = { "--mode", "rpc" };
static const char *const k_codex_args[] = { "app-server", "--listen", "stdio://" };
static const HarnessConfig k_builtins[] = {
    { .name = "native", .description = "Built-in C11 agent loop (ptc, ptc-only, standard)", .protocol = "native",    .builtin = true },
    { .name = "pi",     .description = "earendil-works/pi coding agent (RPC)",               .protocol = "pi-rpc",    .command = "pi",    .args = (char **)k_pi_args,    .n_args = 2, .builtin = true },
    { .name = "oppi",   .description = "huggingface/oppi lean Pi extension (RPC)",           .protocol = "pi-rpc",    .command = "oppi",  .args = (char **)k_pi_args,    .n_args = 2, .builtin = true },
    { .name = "omp",    .description = "can1357/oh-my-pi agent (RPC)",                       .protocol = "pi-rpc",    .command = "omp",   .args = (char **)k_pi_args,    .n_args = 2, .builtin = true },
    { .name = "codex",  .description = "openai/codex app-server (JSON-RPC 2.0)",             .protocol = "codex-rpc", .command = "codex", .args = (char **)k_codex_args, .n_args = 3, .builtin = true },
};
#define N_BUILTINS (sizeof(k_builtins) / sizeof(k_builtins[0]))

static const HarnessConfig *find_custom(const BsConfig *cfg, const char *name) {
    for (size_t i = 0; cfg && name && *name && i < cfg->n_harnesses; i++)
        if (cfg->harnesses[i].name && !strcasecmp(cfg->harnesses[i].name, name)) return &cfg->harnesses[i];
    return NULL;
}
static bool valid_harness_name(const char *s) { if (!s || !*s || s[0] == '.' || strlen(s) > 48) return false; for (size_t i = 0; s[i]; i++) { unsigned char c = (unsigned char)s[i]; if (!isalnum(c) && c != '-' && c != '_' && c != '.') return false; } return true; }
static bool is_jsonl_proto(const char *s) { return s && (!strcmp(s, "bs-jsonl") || !strcmp(s, "jsonl") || !strcmp(s, "plugin")); }
static bool valid_proto_name(const char *s) { return s && (!strcmp(s, "native") || !strcmp(s, "pi-rpc") || !strcmp(s, "codex-rpc") || is_jsonl_proto(s)); }
static const char *canonical_proto(const char *s) { return is_jsonl_proto(s) ? "bs-jsonl" : s; }
static HarnessProto parse_proto(const char *s) { return (s && !strcmp(s, "pi-rpc")) ? HARNESS_PROTO_PI_RPC : (s && !strcmp(s, "codex-rpc")) ? HARNESS_PROTO_CODEX_RPC : is_jsonl_proto(s) ? HARNESS_PROTO_JSONL : HARNESS_PROTO_NATIVE; }
static char *dup_opt(const char *s) { return s ? bs_strdup(s) : NULL; }
static Json *harness_ui_to_json(Arena *a, const HarnessConfig *h) {
    if (!h->ui_badge && !h->ui_color && !h->ui_reasoning) return NULL;
    Json *ui = json_new_obj(a);
    if (h->ui_badge) json_obj_set(a, ui, "badge", json_new_str(a, h->ui_badge));
    if (h->ui_color) json_obj_set(a, ui, "color", json_new_str(a, h->ui_color));
    if (h->ui_reasoning) json_obj_set(a, ui, "reasoning", json_new_str(a, h->ui_reasoning));
    return ui;
}

const char *harness_canonical_name(const BsConfig *cfg, const char *raw) {
    char b[64]; bs_cfg_lower_trim(raw, b, sizeof(b));
    if (!b[0] || !strcmp(b, "bs") || !strcmp(b, "bscode") || !strcmp(b, "default") || !strcmp(b, "native")) return "native";
    for (size_t i = 0; i < N_BUILTINS; i++) if (!strcmp(b, k_builtins[i].name)) return k_builtins[i].name;
    const HarnessConfig *c = find_custom(cfg, b);
    return c ? c->name : NULL;
}
const HarnessConfig *harness_find(const BsConfig *cfg, const char *name) {
    const char *cn = harness_canonical_name(cfg, name);
    if (!cn) return NULL;
    const HarnessConfig *c = find_custom(cfg, cn);
    if (c) return c;
    for (size_t i = 0; i < N_BUILTINS; i++) if (!strcmp(cn, k_builtins[i].name)) return &k_builtins[i];
    return &k_builtins[0];
}
size_t harness_list_configs(const BsConfig *cfg, const HarnessConfig **out, size_t cap) {
    size_t n = 0;
    for (size_t i = 0; i < N_BUILTINS && n < cap; i++) { const HarnessConfig *ovr = find_custom(cfg, k_builtins[i].name); out[n++] = ovr ? ovr : &k_builtins[i]; }
    for (size_t i = 0; cfg && i < cfg->n_harnesses && n < cap; i++) {
        bool bi = false;
        for (size_t j = 0; j < N_BUILTINS; j++) if (cfg->harnesses[i].name && !strcasecmp(cfg->harnesses[i].name, k_builtins[j].name)) { bi = true; break; }
        if (!bi) out[n++] = &cfg->harnesses[i];
    }
    return n;
}
static bool resolve_exec(const char *cmd, char *out, size_t cap) {
    struct stat st;
    if (!cmd || !*cmd) return false;
    if (strchr(cmd, '/')) { if (stat(cmd, &st) != 0 || !S_ISREG(st.st_mode) || access(cmd, X_OK) != 0) return false; snprintf(out, cap, "%s", cmd); return true; }
    return find_in_path(cmd, out, cap);
}
bool harness_resolve_oppi_ext(char *out_ext, size_t cap) {
    if (!out_ext || !cap) return false;
    const char *ee = getenv("BS_OPPI_EXT");
    if (ee && *ee) { snprintf(out_ext, cap, "%s", ee); return true; }
    BsPaths bp; bs_paths_get(&bp); char ext[PATH_MAX] = ""; struct stat st;
    bs_cfg_path_join(ext, sizeof(ext), bp.bs_home, "harnesses/oppi/extension/oppi.ts");
    if (ext[0] && stat(ext, &st) == 0 && S_ISREG(st.st_mode)) snprintf(out_ext, cap, "%s", ext);
    else snprintf(out_ext, cap, "git:github.com/huggingface/oppi");
    return true;
}
bool harness_resolve_cmd(const HarnessConfig *hc, char *out_bin, size_t bin_cap, char *out_hint, size_t hint_cap) {
    if (out_bin && bin_cap) out_bin[0] = '\0';
    if (out_hint && hint_cap) out_hint[0] = '\0';
    if (!hc) return false;
    if (!hc->protocol || !strcmp(hc->protocol, "native")) { if (out_hint && hint_cap) snprintf(out_hint, hint_cap, "built-in"); return true; }
    char bin[PATH_MAX] = "";
    if (hc->command && resolve_exec(hc->command, bin, sizeof(bin))) {
        if (out_bin && bin_cap) snprintf(out_bin, bin_cap, "%s", bin);
        if (out_hint && hint_cap) snprintf(out_hint, hint_cap, "%s", bin);
        return true;
    }
    if (hc->builtin && hc->name && !strcmp(hc->name, "oppi")) {
        char ext[PATH_MAX] = ""; (void)harness_resolve_oppi_ext(ext, sizeof(ext));
        if (resolve_exec("pi", bin, sizeof(bin))) {
            if (out_bin && bin_cap) snprintf(out_bin, bin_cap, "%s", bin);
            if (out_hint && hint_cap) snprintf(out_hint, hint_cap, "pi -e %s", ext);
            return true;
        }
        if (out_hint && hint_cap) snprintf(out_hint, hint_cap, "missing oppi or pi");
        return false;
    }
    if (out_hint && hint_cap) snprintf(out_hint, hint_cap, "missing %s", hc->command ? hc->command : "binary");
    return false;
}
bool harness_probe(const HarnessConfig *hc, char *out_detail, size_t cap) { return harness_resolve_cmd(hc, NULL, 0, out_detail, cap); }
const BsHarnessOps *harness_ops_for(const BsConfig *cfg, const char *name) {
    const HarnessConfig *hc = harness_find(cfg, name); HarnessProto p = hc ? parse_proto(hc->protocol) : HARNESS_PROTO_NATIVE;
    return p == HARNESS_PROTO_PI_RPC ? &bs_harness_pi_ops : p == HARNESS_PROTO_CODEX_RPC ? &bs_harness_codex_ops : p == HARNESS_PROTO_JSONL ? &bs_harness_plugin_ops : &bs_harness_native_ops;
}
const BsHarnessOps bs_harness_native_ops = { "native", HARNESS_PROTO_NATIVE, bs_native_run_turn, bs_native_compact, NULL, NULL };

int agent_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code) {
    return (s && prompt) ? harness_ops_for(&s->cfg, s->harness)->run_turn(s, prompt, imgs, n_imgs, out_final, out_code) : -1;
}
int agent_compact(AgentSession *s) {
    if (!s) return -1;
    const BsHarnessOps *ops = harness_ops_for(&s->cfg, s->harness);
    return ops->compact ? ops->compact(s) : 0;
}
void harness_shutdown(AgentSession *s) {
    if (!s || !s->harness_rt) return;
    const BsHarnessOps *ops = harness_ops_for(&s->cfg, s->harness);
    if (ops->shutdown) ops->shutdown(s);
    s->harness_rt = NULL;
}
void harness_on_config_change(AgentSession *s) {
    if (!s) return;
    const BsHarnessOps *ops = harness_ops_for(&s->cfg, s->harness);
    if (ops->on_config_change) ops->on_config_change(s);
}
int agent_set_harness(AgentSession *s, const char *name) {
    if (!s || !name) return -1;
    const char *cn = harness_canonical_name(&s->cfg, name);
    if (!cn) return -1;
    if (strcmp(s->harness, cn) != 0) {
        harness_shutdown(s);
        snprintf(s->harness, sizeof(s->harness), "%s", cn);
        if (!s->no_session && s->session_file[0]) {
            Buf ev; buf_init(&ev); buf_puts(&ev, "{\"harness\":"); bs_jstr(&ev, cn); buf_push_c(&ev, '}');
            bs_agent_append_session_str(s, "harness/switch", ev.data); buf_free(&ev);
        }
    }
    bs_harness_cache_ui(s);
    return 0;
}

/* ---------- Shared External-Harness Session & Env Helpers ---------- */
static void env_put_kv(char **out, size_t *idx, const char *k, const char *v) {
    size_t nl = strlen(k) + strlen(v) + 2; out[*idx] = (char *)malloc(nl);
    if (!out[*idx]) { abort(); } snprintf(out[(*idx)++], nl, "%s=%s", k, v);
}
char **bs_harness_build_env(const AgentSession *s, const HarnessConfig *hc, const char *ek, const char *ev) {
    (void)s; char **base = build_sanitized_env();
    size_t nb = 0, nh = hc ? hc->n_env : 0; bool has_e = ek && ev && *ek && *ev, dup = false;
    while (base && base[nb]) nb++;
    char **out = (char **)calloc(nb + nh + (has_e ? 1 : 0) + 1, sizeof(char *)); if (!out) abort();
    size_t idx = 0;
    for (size_t i = 0; i < nb; i++) {
        const char *eq = strchr(base[i], '='); size_t kl = eq ? (size_t)(eq - base[i]) : strlen(base[i]);
        bool skip = has_e && strlen(ek) == kl && !strncmp(base[i], ek, kl);
        for (size_t j = 0; j < nh && !skip; j++) skip = strlen(hc->env[j].name) == kl && !strncmp(base[i], hc->env[j].name, kl);
        if (!skip) out[idx++] = base[i]; else free(base[i]);
    }
    free(base);
    for (size_t i = 0; i < nh; i++) { if (has_e && !strcmp(hc->env[i].name, ek)) dup = true; env_put_kv(out, &idx, hc->env[i].name, hc->env[i].value); }
    if (has_e && !dup) env_put_kv(out, &idx, ek, ev);
    out[idx] = NULL; return out;
}
size_t bs_harness_begin_turn(AgentSession *s, const char *prompt) {
    size_t tn = s->turns + 1;
    Buf ts; buf_init(&ts); buf_printf(&ts, "{\"turn\":%zu,\"harness\":", tn); bs_jstr(&ts, s->harness[0] ? s->harness : "native"); buf_push_c(&ts, '}');
    bs_agent_append_session_str(s, "turn/start", ts.data); buf_free(&ts);
    (void)bs_agent_push_user_turn_msg(s, tn, prompt, NULL, 0);
    return tn;
}
void bs_harness_apply_usage(AgentSession *s, uint64_t in_tok, uint64_t out_tok, uint64_t cch_tok, double ttft_ms, double tot_ms, bool commit) {
    LiveStats *st = &s->last_stats;
    if (in_tok) st->prompt_tokens = in_tok;
    if (out_tok) st->completion_tokens = out_tok;
    if (cch_tok) st->cached_tokens = cch_tok;
    if (st->prompt_tokens > 0) { double p = round(((double)st->cached_tokens / (double)st->prompt_tokens) * 1000.0) / 10.0; st->cache_hit_pct = p > 100.0 ? 100.0 : p; }
    if (ttft_ms > 0.0) st->ttft_ms = round(ttft_ms * 10.0) / 10.0;
    if (tot_ms > 0.0) { st->total_ms = tot_ms; if (out_tok > 0) st->decode_tok_s = round(((double)out_tok / (tot_ms / 1000.0)) * 10.0) / 10.0; }
    st->has_stats = (st->prompt_tokens > 0 || st->completion_tokens > 0 || st->ttft_ms > 0.0 || st->decode_tok_s > 0.0);
    if (commit) {
        s->total_in += in_tok; s->total_out += out_tok; s->total_cached += cch_tok;
        if (tot_ms > 0.0 && out_tok > 0) { s->total_decode_tok += (double)out_tok; s->total_decode_s += tot_ms / 1000.0; s->avg_tok_s = round((s->total_decode_tok / s->total_decode_s) * 10.0) / 10.0; }
        if (ttft_ms > 0.0) { s->total_ttft_ms += ttft_ms; s->n_ttft++; s->avg_ttft_ms = round((s->total_ttft_ms / (double)s->n_ttft) * 10.0) / 10.0; }
    }
    if (st->has_stats) bs_agent_emit_ev(s, "stats", NULL, NULL, st, true);
}
void bs_harness_end_turn(AgentSession *s, size_t tn, const char *model, const char *text, const char *think, int rc, LlmErrorCode code, const char *err) {
    if ((text && *text) || (think && *think)) {
        Buf am, ae; buf_init(&am); buf_init(&ae);
        buf_puts(&am, "{\"role\":\"assistant\",\"content\":"); bs_jstr(&am, text ? text : ""); buf_push_c(&am, '}');
        bs_agent_history_push_take(s, &am);
        buf_printf(&ae, "{\"turn\":%zu,\"message\":{\"role\":\"assistant\",\"source\":{\"model\":", tn); bs_jstr(&ae, model ? model : s->harness); buf_puts(&ae, "},\"content\":[");
        bool f = true;
        if (think && *think) { buf_puts(&ae, "{\"type\":\"thinking\",\"thinking\":"); bs_jstr(&ae, think); buf_push_c(&ae, '}'); f = false; }
        if (text && *text) { if (!f) buf_push_c(&ae, ','); buf_puts(&ae, "{\"type\":\"text\",\"text\":"); bs_jstr(&ae, text); buf_push_c(&ae, '}'); }
        const LiveStats *st = &s->last_stats;
        buf_printf(&ae, "]},\"usage\":{\"inputTokens\":%llu,\"outputTokens\":%llu,\"cachedTokens\":%llu,\"cacheHitPct\":%.1f},\"perf\":{\"ttftMs\":%.1f,\"tokPerSec\":%.1f,\"totalMs\":%.1f}}",
                   (unsigned long long)st->prompt_tokens, (unsigned long long)st->completion_tokens, (unsigned long long)st->cached_tokens,
                   isfinite(st->cache_hit_pct) ? st->cache_hit_pct : 0.0, isfinite(st->ttft_ms) ? st->ttft_ms : 0.0, isfinite(st->decode_tok_s) ? st->decode_tok_s : 0.0, isfinite(st->total_ms) ? st->total_ms : 0.0);
        bs_agent_append_session_str(s, "assistant/message", ae.data); buf_free(&ae);
    }
    s->turns++;
    Buf te; buf_init(&te);
    if (rc == 0) buf_printf(&te, "{\"turn\":%zu,\"reason\":{\"kind\":\"completed\"}}", tn);
    else {
        const char *cs = llm_error_code_str(code), *ms = (err && *err) ? err : cs;
        if (err && *err) snprintf(s->last_err, sizeof(s->last_err), "%s", err);
        buf_printf(&te, "{\"turn\":%zu,\"reason\":{\"kind\":\"error\",\"code\":", tn); bs_jstr(&te, cs); buf_puts(&te, ",\"message\":"); bs_jstr(&te, ms); buf_puts(&te, "}}");
    }
    bs_agent_append_session_str(s, "turn/end", te.data); buf_free(&te);
}

/* ---------- Config JSON Helpers ---------- */
static void free_one_harness(HarnessConfig *h) {
    free(h->name); free(h->description); free(h->protocol); free(h->command); str_list_free(h->args, h->n_args);
    free(h->ui_badge); free(h->ui_color); free(h->ui_reasoning); free(h->plugin_dir); free(h->lora);
    for (size_t i = 0; h->env && i < h->n_env; i++) { free((void *)h->env[i].name); free((void *)h->env[i].value); }
    free(h->env); memset(h, 0, sizeof(*h));
}
void harness_cfg_free(HarnessConfig *items, size_t n) { for (size_t i = 0; items && i < n; i++) free_one_harness(&items[i]); free(items); }
HarnessConfig *harness_cfg_clone(const HarnessConfig *src, size_t n) {
    if (!src || !n) return NULL;
    HarnessConfig *dst = (HarnessConfig *)calloc(n, sizeof(HarnessConfig)); if (!dst) abort();
    for (size_t i = 0; i < n; i++) {
        dst[i].name = bs_strdup(src[i].name); dst[i].description = dup_opt(src[i].description); dst[i].protocol = bs_strdup(src[i].protocol);
        dst[i].command = dup_opt(src[i].command); dst[i].ui_badge = dup_opt(src[i].ui_badge); dst[i].ui_color = dup_opt(src[i].ui_color);
        dst[i].ui_reasoning = dup_opt(src[i].ui_reasoning); dst[i].plugin_dir = dup_opt(src[i].plugin_dir); dst[i].lora = dup_opt(src[i].lora);
        dst[i].builtin = src[i].builtin; dst[i].from_plugin_dir = src[i].from_plugin_dir;
        if (src[i].n_args) { dst[i].args = (char **)calloc(src[i].n_args, sizeof(char *)); for (size_t k = 0; k < src[i].n_args; k++) dst[i].args[k] = bs_strdup(src[i].args[k]); dst[i].n_args = src[i].n_args; }
        if (src[i].n_env) { dst[i].env = (HttpHeader *)calloc(src[i].n_env, sizeof(HttpHeader)); for (size_t k = 0; k < src[i].n_env; k++) { dst[i].env[k].name = bs_strdup(src[i].env[k].name); dst[i].env[k].value = bs_strdup(src[i].env[k].value); } dst[i].n_env = src[i].n_env; }
    }
    return dst;
}
static void parse_harness_ui(const Json *hv, HarnessConfig *h) {
    const Json *ui = json_get(hv, "ui"); if (ui && ui->kind != J_OBJ) ui = NULL;
    const char *bg = ui ? json_str(ui, "badge", NULL) : NULL, *cl = ui ? json_str(ui, "color", NULL) : NULL, *rs = ui ? json_str(ui, "reasoning", NULL) : NULL;
    if (!bg) bg = json_str(hv, "badge", NULL);
    if (!cl) cl = json_str(hv, "color", NULL);
    if (!rs) rs = json_str(hv, "reasoning", NULL);
    if (bg && *bg) h->ui_badge = bs_strdup(bg);
    if (cl && *cl) h->ui_color = bs_strdup(cl);
    if (rs && *rs) { bool ok = false; uint8_t rm = harness_parse_reasoning(rs, true, &ok); if (ok) h->ui_reasoning = bs_strdup(harness_reasoning_name(rm)); }
}
void harness_cfg_parse(const Json *obj, HarnessConfig **out, size_t *out_n) {
    if (!obj || obj->kind != J_OBJ || !out || !out_n) return;
    harness_cfg_free(*out, *out_n); *out = NULL; *out_n = 0;
    if (!obj->u.obj.len) return;
    HarnessConfig *arr = (HarnessConfig *)calloc(obj->u.obj.len, sizeof(HarnessConfig)); if (!arr) abort();
    size_t n = 0;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        const char *key = obj->u.obj.items[i].key; const Json *hv = obj->u.obj.items[i].val;
        const char *proto = (hv && hv->kind == J_OBJ) ? json_str(hv, "protocol", NULL) : NULL;
        if (!valid_harness_name(key) || !valid_proto_name(proto)) continue;
        HarnessConfig *h = &arr[n++]; h->name = bs_strdup(key); h->protocol = bs_strdup(canonical_proto(proto));
        const char *cmd = json_str(hv, "command", NULL), *desc = json_str(hv, "description", NULL), *lr = json_str(hv, "lora", json_str(hv, "adapter", NULL));
        if (cmd && *cmd) { h->command = bs_strdup(cmd); }
        if (desc && *desc) { h->description = bs_strdup(desc); }
        if (lr && *lr && strcasecmp(lr, "inherit") && bs_lora_valid(lr)) h->lora = bs_strdup(lr);
        parse_harness_ui(hv, h);
        const Json *ja = json_get(hv, "args"), *je = json_get(hv, "env");
        if (ja && ja->kind == J_ARR && ja->u.arr.len) {
            h->args = (char **)calloc(ja->u.arr.len, sizeof(char *));
            for (size_t k = 0; k < ja->u.arr.len; k++) if (ja->u.arr.items[k]->kind == J_STR) h->args[h->n_args++] = bs_strdup(ja->u.arr.items[k]->u.str.s);
        }
        if (je && je->kind == J_OBJ && je->u.obj.len) {
            h->env = (HttpHeader *)calloc(je->u.obj.len, sizeof(HttpHeader));
            for (size_t k = 0; k < je->u.obj.len; k++) if (je->u.obj.items[k].val->kind == J_STR) { h->env[h->n_env].name = bs_strdup(je->u.obj.items[k].key); h->env[h->n_env++].value = bs_strdup(je->u.obj.items[k].val->u.str.s); }
        }
    }
    if (!n) free(arr); else { *out = arr; *out_n = n; }
}
Json *harness_cfg_to_json(Arena *a, const HarnessConfig *items, size_t n) {
    Json *root = json_new_obj(a);
    for (size_t i = 0; i < n; i++) {
        const HarnessConfig *h = &items[i]; if (!h->name || !h->protocol || h->from_plugin_dir) continue;
        Json *o = json_new_obj(a); json_obj_set(a, o, "protocol", json_new_str(a, h->protocol));
        if (h->command && *h->command) json_obj_set(a, o, "command", json_new_str(a, h->command));
        if (h->description && *h->description) json_obj_set(a, o, "description", json_new_str(a, h->description));
        if (h->lora && *h->lora) json_obj_set(a, o, "lora", json_new_str(a, h->lora));
        if (h->n_args) { Json *ja = json_new_arr(a); for (size_t k = 0; k < h->n_args; k++) json_arr_push(a, ja, json_new_str(a, h->args[k])); json_obj_set(a, o, "args", ja); }
        if (h->n_env) { Json *je = json_new_obj(a); for (size_t k = 0; k < h->n_env; k++) json_obj_set(a, je, h->env[k].name, json_new_str(a, h->env[k].value)); json_obj_set(a, o, "env", je); }
        Json *ui = harness_ui_to_json(a, h); if (ui) json_obj_set(a, o, "ui", ui);
        json_obj_set(a, root, h->name, o);
    }
    return root;
}

/* ---------- Fast Buffered Subprocess Transport (BsProc) ---------- */
static void set_fd_flags(int fd, bool nb) { int fl = fcntl(fd, F_GETFD, 0); if (fl >= 0) (void)fcntl(fd, F_SETFD, fl | FD_CLOEXEC); if (nb && (fl = fcntl(fd, F_GETFL, 0)) >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK); }
static int make_pipe_cloexec(int fds[2]) {
#ifdef __linux__
    return pipe2(fds, O_CLOEXEC);
#else
    if (pipe(fds) != 0) return -1;
    set_fd_flags(fds[0], false); set_fd_flags(fds[1], false); return 0;
#endif
}
static void append_stderr_tail(BsProc *p, const char *data, size_t n) {
    size_t cap = sizeof(p->stderr_tail) - 1; if (n > cap) { data += n - cap; n = cap; }
    if (p->stderr_len + n > cap) { size_t d = p->stderr_len + n - cap; memmove(p->stderr_tail, p->stderr_tail + d, p->stderr_len - d); p->stderr_len -= d; }
    memcpy(p->stderr_tail + p->stderr_len, data, n); p->stderr_len += n; p->stderr_tail[p->stderr_len] = '\0';
}
static void drain_stderr_nb(BsProc *p) {
    if (p->stderr_fd < 0) return;
    char tmp[1024];
    for (;;) { ssize_t r = read(p->stderr_fd, tmp, sizeof(tmp)); if (r > 0) append_stderr_tail(p, tmp, (size_t)(r > (ssize_t)sizeof(tmp) ? (ssize_t)sizeof(tmp) : r)); else if (r == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { close(p->stderr_fd); p->stderr_fd = -1; break; } else if (errno != EINTR) break; }
}
void bs_proc_format_err(const BsProc *p, const char *pfx, char *out, size_t cap) {
    char tail[220] = "";
    if (p && p->stderr_len > 0) {
        size_t off = p->stderr_len > 200 ? p->stderr_len - 200 : 0;
        while (off < p->stderr_len && ((unsigned char)p->stderr_tail[off] & 0xC0U) == 0x80U) off++;
        size_t n = p->stderr_len - off; if (n >= sizeof(tail)) n = sizeof(tail) - 1;
        memcpy(tail, p->stderr_tail + off, n); tail[n] = '\0'; trim_ascii(tail);
    }
    const char *base = (pfx && *pfx) ? pfx : "process exited unexpectedly";
    if (tail[0]) snprintf(out, cap, "%s: %s", base, tail); else snprintf(out, cap, "%s", base);
}
int bs_proc_spawn(char *const argv[], char *const envp[], const char *cwd, BsProc *out) {
    if (!argv || !argv[0] || !out) return -1;
    memset(out, 0, sizeof(*out)); out->stdin_fd = out->stdout_fd = out->stderr_fd = -1; signal(SIGPIPE, SIG_IGN);
    char resolved[PATH_MAX]; const char *exec_path = argv[0];
    if (envp && !strchr(argv[0], '/')) {
        if (!find_in_path(argv[0], resolved, sizeof(resolved))) { snprintf(out->stderr_tail, sizeof(out->stderr_tail), "executable not found: %s", argv[0]); out->stderr_len = strlen(out->stderr_tail); return -1; }
        exec_path = resolved;
    }
    int pi[2] = {-1,-1}, po[2] = {-1,-1}, pe[2] = {-1,-1};
    if (make_pipe_cloexec(pi) != 0 || make_pipe_cloexec(po) != 0 || make_pipe_cloexec(pe) != 0) {
        int *fds[6] = {&pi[0],&pi[1],&po[0],&po[1],&pe[0],&pe[1]}; for (int i = 0; i < 6; i++) if (*fds[i] >= 0) close(*fds[i]); return -1;
    }
    pid_t pid = fork();
    if (pid < 0) { close(pi[0]); close(pi[1]); close(po[0]); close(po[1]); close(pe[0]); close(pe[1]); return -1; }
    if (pid == 0) {
        (void)setpgid(0, 0); signal(SIGPIPE, SIG_DFL);
        int sfd[3] = { pi[0], po[1], pe[1] };
        for (int i = 0; i < 3; i++) if (sfd[i] < 3) { int nf = fcntl(sfd[i], F_DUPFD_CLOEXEC, 3); if (nf < 0) _exit(127); sfd[i] = nf; }
        for (int i = 0; i < 3; i++) if (dup2(sfd[i], i) < 0) _exit(127);
        if (cwd && *cwd && chdir(cwd) != 0) _exit(127);
        if (envp) execve(exec_path, argv, envp); else execvp(argv[0], argv);
        _exit(127);
    }
    (void)setpgid(pid, pid); close(pi[0]); close(po[1]); close(pe[1]);
    set_fd_flags(pi[1], true); set_fd_flags(po[0], true); set_fd_flags(pe[0], true);
    out->pid = pid; out->stdin_fd = pi[1]; out->stdout_fd = po[0]; out->stderr_fd = pe[0];
    out->rbuf = (char *)malloc(BS_PROC_RBUF_CAP); if (!out->rbuf) abort();
    out->rcap = BS_PROC_RBUF_CAP; return 0;
}
int bs_proc_write_line(BsProc *p, const char *data, size_t len) {
    if (!p || p->stdin_fd < 0) return -1;
    uint64_t dl = now_mono_ms() + 5000;
    for (size_t seg = 0; seg < 2; seg++) {
        const char *buf = seg == 0 ? data : "\n"; size_t total = seg == 0 ? len : 1;
        for (size_t off = 0; off < total; ) {
            ssize_t w = write(p->stdin_fd, buf + off, total - off);
            if (w > 0) { off += (size_t)w; continue; }
            if (w < 0 && errno == EINTR) continue;
            if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                drain_stderr_nb(p);
                int rem = (int)(dl > now_mono_ms() ? dl - now_mono_ms() : 0);
                struct pollfd pf[2] = { { p->stdin_fd, POLLOUT, 0 }, { p->stderr_fd, POLLIN, 0 } };
                int pr = poll(pf, (nfds_t)(p->stderr_fd >= 0 ? 2 : 1), rem > 50 ? 50 : rem);
                if (rem <= 0 || pr < 0 || (pf[0].revents & (POLLERR | POLLHUP | POLLNVAL))) return -1;
                if (p->stderr_fd >= 0 && (pf[1].revents & (POLLIN | POLLHUP | POLLERR))) drain_stderr_nb(p);
                continue;
            }
            return -1;
        }
    }
    return 0;
}
static bool take_buffered_line_from(BsProc *p, size_t scan_from, Buf *out_line) {
    if (p->rpos >= p->rlen) return false;
    if (scan_from < p->rpos) scan_from = p->rpos;
    char *nl = (char *)memchr(p->rbuf + scan_from, '\n', p->rlen - scan_from);
    if (!nl) return false;
    size_t n = (size_t)(nl - (p->rbuf + p->rpos)), t = (n && p->rbuf[p->rpos + n - 1] == '\r') ? n - 1 : n;
    buf_clear(out_line); buf_push(out_line, p->rbuf + p->rpos, t);
    p->rpos += n + 1; if (p->rpos == p->rlen) p->rpos = p->rlen = 0;
    return true;
}
int bs_proc_read_line(BsProc *p, int timeout_ms, volatile sig_atomic_t *cancel, Buf *out_line) {
    if (!p || !out_line) return -1;
    if (take_buffered_line_from(p, p->rpos, out_line)) return 1;
    if (p->stdout_fd < 0) { if (p->rpos < p->rlen) { size_t n = p->rlen - p->rpos; if (n && p->rbuf[p->rpos + n - 1] == '\r') n--; buf_clear(out_line); buf_push(out_line, p->rbuf + p->rpos, n); p->rpos = p->rlen = 0; return 1; } return -1; }
    uint64_t dl = timeout_ms >= 0 ? (now_mono_ms() + (uint64_t)timeout_ms) : 0;
    for (;;) {
        if (cancel && __atomic_load_n(cancel, __ATOMIC_ACQUIRE)) return 0;
        if (p->rlen + 4096 > p->rcap) {
            if (p->rpos > 0) { size_t rem = p->rlen - p->rpos; if (rem) memmove(p->rbuf, p->rbuf + p->rpos, rem); p->rpos = 0; p->rlen = rem; }
            if (p->rlen + 4096 > p->rcap) {
                size_t ncap = p->rcap ? p->rcap * 2 : BS_PROC_RBUF_CAP;
                if (ncap > 32U * 1024U * 1024U) { append_stderr_tail(p, "RPC line exceeded 32 MiB", 24); close(p->stdout_fd); p->stdout_fd = -1; return -1; }
                p->rbuf = (char *)realloc(p->rbuf, ncap); if (!p->rbuf) abort(); p->rcap = ncap;
            }
        }
        size_t prev_len = p->rlen; ssize_t r = read(p->stdout_fd, p->rbuf + p->rlen, p->rcap - p->rlen);
        if (r > 0) { p->rlen += (size_t)r; if (take_buffered_line_from(p, prev_len, out_line)) return 1; continue; }
        drain_stderr_nb(p);
        if (r == 0) { close(p->stdout_fd); p->stdout_fd = -1; if (p->rpos < p->rlen) { size_t n = p->rlen - p->rpos; if (n && p->rbuf[p->rpos + n - 1] == '\r') n--; buf_clear(out_line); buf_push(out_line, p->rbuf + p->rpos, n); p->rpos = p->rlen = 0; return 1; } return -1; }
        if (errno == EINTR) continue;
        if (errno != EAGAIN && errno != EWOULDBLOCK) { close(p->stdout_fd); p->stdout_fd = -1; return -1; }
        int wait_ms = 50; if (timeout_ms >= 0) { uint64_t now = now_mono_ms(); if (now >= dl) return 0; uint64_t left = dl - now; wait_ms = left < 50 ? (int)left : 50; }
        struct pollfd pfds[2] = { { p->stdout_fd, POLLIN, 0 }, { p->stderr_fd, POLLIN, 0 } }; int nf = p->stderr_fd >= 0 ? 2 : 1;
        if (poll(pfds, (nfds_t)nf, wait_ms) < 0 && errno != EINTR) { close(p->stdout_fd); p->stdout_fd = -1; return -1; }
        if (nf == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) drain_stderr_nb(p);
    }
}
void bs_proc_close(BsProc *p, int grace_ms) {
    if (!p) return;
    if (p->stdin_fd >= 0) { close(p->stdin_fd); p->stdin_fd = -1; }
    if (p->pid > 0) {
        int st = 0; bool reaped = false; pid_t w = 0; uint64_t dl = now_mono_ms() + (uint64_t)(grace_ms > 0 ? grace_ms : 0);
        for (;;) { drain_stderr_nb(p); w = waitpid(p->pid, &st, WNOHANG); if (w == p->pid || (w < 0 && errno == ECHILD)) { reaped = true; break; } if (now_mono_ms() >= dl) break; bs_sleep_ms(10); }
        if (!reaped) { (void)kill(-p->pid, SIGTERM); uint64_t dl2 = now_mono_ms() + 200; while (!reaped && now_mono_ms() < dl2) { drain_stderr_nb(p); w = waitpid(p->pid, &st, WNOHANG); if (w == p->pid || (w < 0 && errno == ECHILD)) { reaped = true; break; } bs_sleep_ms(10); } }
        if (!reaped) { (void)kill(-p->pid, SIGKILL); while (waitpid(p->pid, &st, 0) < 0 && errno == EINTR) {} }
        p->pid = -1;
    }
    drain_stderr_nb(p);
    if (p->stdout_fd >= 0) { close(p->stdout_fd); p->stdout_fd = -1; }
    if (p->stderr_fd >= 0) { close(p->stderr_fd); p->stderr_fd = -1; }
    free(p->rbuf); p->rbuf = NULL; p->rcap = p->rpos = p->rlen = 0;
}

/* ---------- CLI: bscode harness ---------- */
static void harness_print_list(const BsConfig *cfg, bool as_json, bool probe) {
    const HarnessConfig *list[64]; size_t n = harness_list_configs(cfg, list, 64);
    const char *act = harness_canonical_name(cfg, cfg->harness); if (!act) act = "native";
    char prov[64], bm[160], em[192]; split_model_target(cfg->model, cfg->provider, prov, sizeof(prov), bm, sizeof(bm));
    if (as_json) {
        Arena a; arena_init(&a, 4096); Json *arr = json_new_arr(&a);
        for (size_t i = 0; i < n; i++) {
            char det[PATH_MAX] = ""; bool ok = probe ? harness_probe(list[i], det, sizeof(det)) : false;
            const char *rl = bs_harness_resolve_lora_cfg(cfg, list[i]->name, cfg->lora_override), *el = (!*rl || !strcasecmp(rl, "none") || !strcasecmp(rl, "off")) ? "" : rl;
            bs_model_with_lora(cfg, prov, bm, rl, em, sizeof(em));
            Json *o = json_new_obj(&a); json_obj_set(&a, o, "name", json_new_str(&a, list[i]->name)); json_obj_set(&a, o, "protocol", json_new_str(&a, list[i]->protocol));
            json_obj_set(&a, o, "active", json_new_bool(&a, !strcmp(list[i]->name, act))); json_obj_set(&a, o, "builtin", json_new_bool(&a, list[i]->builtin));
            json_obj_set(&a, o, "source", json_new_str(&a, list[i]->builtin ? "builtin" : list[i]->from_plugin_dir ? "plugin" : "config"));
            json_obj_set(&a, o, "lora", json_new_str(&a, list[i]->lora ? list[i]->lora : "")); json_obj_set(&a, o, "effective_lora", json_new_str(&a, el)); json_obj_set(&a, o, "effective_model", json_new_str(&a, em));
            if (list[i]->command) json_obj_set(&a, o, "command", json_new_str(&a, list[i]->command));
            if (list[i]->description) json_obj_set(&a, o, "description", json_new_str(&a, list[i]->description));
            Json *ui = harness_ui_to_json(&a, list[i]); if (ui) json_obj_set(&a, o, "ui", ui);
            if (probe) { json_obj_set(&a, o, "ready", json_new_bool(&a, ok)); json_obj_set(&a, o, "detail", json_new_str(&a, det)); }
            json_arr_push(&a, arr, o);
        }
        Buf jb; buf_init(&jb); json_write(&jb, arr); printf("%s\n", jb.data); buf_free(&jb); arena_free(&a); return;
    }
    for (size_t i = 0; i < n; i++) {
        char det[PATH_MAX] = "", ls[80] = ""; bool ok = probe ? harness_probe(list[i], det, sizeof(det)) : true;
        const char *rl = bs_harness_resolve_lora_cfg(cfg, list[i]->name, cfg->lora_override);
        if (rl && *rl && strcasecmp(rl, "none") && strcasecmp(rl, "off")) snprintf(ls, sizeof(ls), " [lora:%s]", rl);
        printf("%c %-12s %-10s %s%s%s\n", !strcmp(list[i]->name, act) ? '*' : ' ', list[i]->name, list[i]->protocol, probe ? (ok ? "ready  " : "miss   ") : "", probe ? det : (list[i]->description ? list[i]->description : ""), ls);
    }
}
static int harness_cli_add(int argc, char **argv, const char *cwd) {
    if (argc < 1) { fprintf(stderr, "Usage: bscode harness add <name> --protocol native|bs-jsonl|pi-rpc|codex-rpc --cmd <bin> [--lora <a>] [...]\n"); return 2; }
    const char *name = argv[0], *proto = NULL, *cmd = NULL, *desc = NULL; HarnessConfig nh = {0};
    if (!valid_harness_name(name)) { fprintf(stderr, "bscode: invalid harness name %s\n", name); return 2; }
    for (int i = 1; i < argc; i++) { const char *a = argv[i], *v = (i + 1 < argc) ? argv[i + 1] : NULL;
        if (!strcmp(a, "--protocol") && v) { proto = v; i++; } else if ((!strcmp(a, "--cmd") || !strcmp(a, "--command")) && v) { cmd = v; i++; } else if (!strcmp(a, "--desc") && v) { desc = v; i++; }
        else if ((!strcmp(a, "--lora") || !strcmp(a, "--adapter")) && v) { if (!bs_lora_valid(v)) { fprintf(stderr, "bscode: invalid --lora %s\n", v); free_one_harness(&nh); return 2; } free(nh.lora); nh.lora = (*v && strcasecmp(v, "inherit")) ? bs_strdup(v) : NULL; i++; }
        else if (!strcmp(a, "--badge") && v) { free(nh.ui_badge); nh.ui_badge = bs_strdup(v); i++; } else if (!strcmp(a, "--color") && v) { free(nh.ui_color); nh.ui_color = bs_strdup(v); i++; }
        else if (!strcmp(a, "--reasoning") && v) { bool ok = false; uint8_t rm = harness_parse_reasoning(v, true, &ok); if (!ok) { fprintf(stderr, "bscode: invalid --reasoning %s\n", v); free_one_harness(&nh); return 2; } free(nh.ui_reasoning); nh.ui_reasoning = bs_strdup(harness_reasoning_name(rm)); i++; }
        else if (!strcmp(a, "--arg") && v) { char **na = (char **)realloc(nh.args, (nh.n_args + 1) * sizeof(char *)); if (!na) abort(); nh.args = na; nh.args[nh.n_args++] = bs_strdup(v); i++; }
        else if (!strcmp(a, "--env") && v) { const char *eq = strchr(v, '='); if (!eq || eq == v) { fprintf(stderr, "bscode: invalid --env %s\n", v); free_one_harness(&nh); return 2; } HttpHeader *ne = (HttpHeader *)realloc(nh.env, (nh.n_env + 1) * sizeof(HttpHeader)); if (!ne) abort(); nh.env = ne; char *ek = (char *)malloc((size_t)(eq - v) + 1); if (!ek) abort(); memcpy(ek, v, (size_t)(eq - v)); ek[eq - v] = '\0'; nh.env[nh.n_env].name = ek; nh.env[nh.n_env++].value = bs_strdup(eq + 1); i++; }
        else { fprintf(stderr, "bscode: unknown or incomplete flag: %s\n", a); free_one_harness(&nh); return 2; } }
    if (!valid_proto_name(proto) || (strcmp(proto, "native") != 0 && (!cmd || !*cmd))) { fprintf(stderr, "bscode: harness add requires --protocol native|pi-rpc|codex-rpc|bs-jsonl and --cmd <bin>\n"); free_one_harness(&nh); return 2; }
    nh.name = bs_strdup(name); nh.protocol = bs_strdup(canonical_proto(proto)); if (cmd) nh.command = bs_strdup(cmd); if (desc) nh.description = bs_strdup(desc);
    BsConfig cfg; config_load(&cfg, cwd, false); ssize_t upd = -1; for (size_t i = 0; i < cfg.n_harnesses; i++) if (!strcasecmp(cfg.harnesses[i].name, name)) { upd = (ssize_t)i; break; }
    if (upd >= 0) { free_one_harness(&cfg.harnesses[upd]); cfg.harnesses[upd] = nh; } else { HarnessConfig *ng = (HarnessConfig *)realloc(cfg.harnesses, (cfg.n_harnesses + 1) * sizeof(HarnessConfig)); if (!ng) abort(); cfg.harnesses = ng; cfg.harnesses[cfg.n_harnesses++] = nh; }
    int rc = config_save_user(&cfg) == 0 ? 0 : 1; if (!rc) printf("added harness %s (%s)\n", name, nh.protocol); config_free(&cfg); return rc;
}
int harness_cli(int argc, char **argv, const char *cwd) {
    if (argc >= 1 && !strcmp(argv[0], "init")) return harness_init_cli(argc - 1, argv + 1, cwd);
    if (argc >= 1 && !strcmp(argv[0], "test")) return harness_test_cli(argc - 1, argv + 1, cwd);
    if (argc >= 1 && !strcmp(argv[0], "lora")) return harness_lora_cli(argc - 1, argv + 1, cwd);
    if (argc >= 1 && !strcmp(argv[0], "add")) return harness_cli_add(argc - 1, argv + 1, cwd);
    bool js = false, proj = false, prb = false; int np = 0; const char **pos = (const char **)calloc((size_t)(argc > 0 ? argc : 1), sizeof(const char *)); if (!pos) abort();
    for (int i = 0; i < argc; i++) { if (!strcmp(argv[i], "--json")) js = true; else if (!strcmp(argv[i], "--project")) proj = true; else if (!strcmp(argv[i], "--probe")) prb = true; else pos[np++] = argv[i]; }
    const char *sub = (np > 0 && pos[0][0] != '-') ? pos[0] : "list";
    bool user_only = (!strcmp(sub, "use") && !proj) || !strcmp(sub, "remove") || !strcmp(sub, "rm");
    BsConfig cfg; config_load(&cfg, cwd, !user_only); int rc = 0;
    if (!strcmp(sub, "list") || !strcmp(sub, "doctor")) harness_print_list(&cfg, js, !strcmp(sub, "doctor") || prb);
    else if (!strcmp(sub, "use") && np >= 2) {
        Buf err; buf_init(&err);
        if (setting_apply(&cfg, "harness", pos[1], proj, &err) != 0) { fprintf(stderr, "bscode: %s\n", err.data ? err.data : "invalid harness"); rc = 2; }
        else { rc = (proj ? config_save_project(&cfg, cwd) : config_save_user(&cfg)) == 0 ? 0 : 1; if (!rc) printf("harness: %s (%s)\n", cfg.harness, proj ? "project" : "user"); }
        buf_free(&err);
    } else if ((!strcmp(sub, "remove") || !strcmp(sub, "rm")) && np >= 2) {
        size_t w = 0; bool hit = false, pdir = false; char ppath[PATH_MAX] = "";
        for (size_t i = 0; i < cfg.n_harnesses; i++) if (!strcasecmp(cfg.harnesses[i].name, pos[1])) { if (cfg.harnesses[i].from_plugin_dir) { pdir = true; snprintf(ppath, sizeof(ppath), "%s", cfg.harnesses[i].plugin_dir ? cfg.harnesses[i].plugin_dir : ""); cfg.harnesses[w++] = cfg.harnesses[i]; } else { free_one_harness(&cfg.harnesses[i]); hit = true; } } else cfg.harnesses[w++] = cfg.harnesses[i];
        if (pdir) { fprintf(stderr, "bscode: %s is a drop-in plugin; remove with: rm -rf %s\n", pos[1], ppath); rc = 1; }
        else if (!hit) { fprintf(stderr, "bscode: custom harness not found: %s\n", pos[1]); rc = 1; }
        else { cfg.n_harnesses = w; if (!harness_canonical_name(&cfg, cfg.harness)) { free(cfg.harness); cfg.harness = bs_strdup("native"); } rc = config_save_user(&cfg) == 0 ? 0 : 1; }
    } else { fprintf(stderr, "Usage: bscode harness list|doctor|use <name> [--project]|lora [name] [adapter|none|clear|inherit] [--project] [--json]|init <name> [...]|test <name> [--json]|add <name> --protocol native|bs-jsonl|pi-rpc|codex-rpc --cmd <bin> [--lora <a>] [...]|remove <name>\n"); rc = 2; }
    free(pos); config_free(&cfg); return rc;
}
