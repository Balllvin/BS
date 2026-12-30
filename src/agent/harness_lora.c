#include "bs_agent.h"

static bool is_reserved_or_suffix(const char *sfx) {
    return !strcasecmp(sfx, ":free") || !strcasecmp(sfx, ":nitro") ||
           !strcasecmp(sfx, ":floor") || !strcasecmp(sfx, ":exacto") ||
           !strcasecmp(sfx, ":online");
}

static bool is_lora_unset(const char *s) {
    return !s || !*s || !strcasecmp(s, "inherit");
}

static bool is_lora_off(const char *s) {
    return s && (!strcasecmp(s, "none") || !strcasecmp(s, "off"));
}

static bool valid_lora_key(const char *s) {
    if (!s || !*s || s[0] == '.' || strlen(s) > 48) return false;
    for (size_t i = 0; s[i]; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != '-') return false;
    }
    return true;
}

static bool provider_has_model(const BsConfig *cfg, const char *provider, const char *id) {
    const ProviderConfig *pc = (cfg && provider && *provider) ? config_find_provider(cfg, provider) : NULL;
    for (size_t i = 0; pc && id && *id && i < pc->n_models; i++)
        if (pc->models[i] && !strcmp(pc->models[i], id)) return true;
    return false;
}

bool bs_lora_valid(const char *s) {
    if (is_lora_unset(s) || is_lora_off(s)) return true;
    size_t n = strlen(s);
    if (n > 63 || s[0] == '-' || strstr(s, "..")) return false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!isalnum(c) && c != '.' && c != '_' && c != ':' && c != '/' && c != '+' && c != '-') return false;
    }
    return true;
}

const char *bs_model_base_root(const BsConfig *cfg, const char *provider, const char *model, char *out, size_t cap) {
    (void)cfg;
    if (!out || !cap) return "";
    if (!model || !*model) { out[0] = '\0'; return out; }
    snprintf(out, cap, "%s", model);
    if (!provider || !*provider || !strcasecmp(provider, "openrouter")) return out;
    char *sl = strrchr(out, '/');
    char *tail = sl ? sl + 1 : out;
    char *col = strrchr(tail, ':');
    char *pls = strrchr(tail, '+');
    char *sep = (col && pls) ? (col > pls ? col : pls) : (col ? col : pls);
    if (sep && sep != tail && sep[1] && !is_reserved_or_suffix(sep)) *sep = '\0';
    return out;
}

void bs_model_with_lora(const BsConfig *cfg, const char *provider, const char *base_model, const char *lora, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (is_lora_unset(lora)) { snprintf(out, cap, "%s", base_model ? base_model : ""); return; }
    if (is_lora_off(lora)) { (void)bs_model_base_root(cfg, provider, base_model, out, cap); return; }
    if (strchr(lora, '/')) { snprintf(out, cap, "%s", lora); return; }
    char root[192];
    (void)bs_model_base_root(cfg, provider, base_model, root, sizeof(root));
    if (!root[0]) return;
    if (lora[0] == ':' || lora[0] == '+') { snprintf(out, cap, "%s%s", root, lora); return; }
    char plus_cand[260];
    snprintf(plus_cand, sizeof(plus_cand), "%s+%s", root, lora);
    if (provider_has_model(cfg, provider, plus_cand)) snprintf(out, cap, "%s", plus_cand);
    else snprintf(out, cap, "%s:%s", root, lora);
}

const char *bs_harness_find_lora_map(const BsConfig *cfg, const char *harness) {
    if (!cfg || !harness || !*harness || !cfg->n_harness_loras) return NULL;
    const char *cn = harness_canonical_name(cfg, harness);
    const char *key = cn ? cn : harness;
    for (size_t i = 0; i < cfg->n_harness_loras; i++) {
        const char *k = cfg->harness_loras[i].name;
        if (k && (!strcasecmp(k, key) || !strcasecmp(k, harness))) {
            const char *v = cfg->harness_loras[i].value;
            return (v && *v) ? v : NULL;
        }
    }
    return NULL;
}

int bs_harness_set_lora_map(BsConfig *cfg, const char *harness, const char *adapter) {
    if (!cfg || !harness || !*harness || !bs_lora_valid(adapter)) return -1;
    const char *cn = harness_canonical_name(cfg, harness);
    const char *key = cn ? cn : harness;
    if (!valid_lora_key(key)) return -1;
    bool rm = is_lora_unset(adapter) || !strcasecmp(adapter, "clear");
    const char *val = (!rm && !strcasecmp(adapter, "off")) ? "none" : adapter;
    ssize_t hit = -1;
    for (size_t i = 0; i < cfg->n_harness_loras; i++) {
        const char *k = cfg->harness_loras[i].name;
        if (k && (!strcasecmp(k, key) || !strcasecmp(k, harness))) { hit = (ssize_t)i; break; }
    }
    if (rm) {
        if (hit < 0) return 0;
        free((void *)cfg->harness_loras[hit].name);
        free((void *)cfg->harness_loras[hit].value);
        if ((size_t)hit + 1 < cfg->n_harness_loras)
            memmove(&cfg->harness_loras[hit], &cfg->harness_loras[hit + 1], (cfg->n_harness_loras - (size_t)hit - 1) * sizeof(HttpHeader));
        cfg->n_harness_loras--;
        if (!cfg->n_harness_loras) { free(cfg->harness_loras); cfg->harness_loras = NULL; }
        return 0;
    }
    if (hit >= 0) {
        char *nv = bs_strdup(val);
        free((void *)cfg->harness_loras[hit].value);
        cfg->harness_loras[hit].value = nv;
        return 0;
    }
    HttpHeader *grown = (HttpHeader *)realloc(cfg->harness_loras, (cfg->n_harness_loras + 1) * sizeof(HttpHeader));
    if (!grown) abort();
    cfg->harness_loras = grown;
    cfg->harness_loras[cfg->n_harness_loras].name = bs_strdup(key);
    cfg->harness_loras[cfg->n_harness_loras].value = bs_strdup(val);
    cfg->n_harness_loras++;
    return 0;
}

void bs_harness_loras_parse(BsConfig *cfg, const Json *obj) {
    if (!cfg || !obj || obj->kind != J_OBJ) return;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        const char *k = obj->u.obj.items[i].key;
        const Json *v = obj->u.obj.items[i].val;
        if (v && v->kind == J_STR && bs_lora_valid(v->u.str.s))
            (void)bs_harness_set_lora_map(cfg, k, v->u.str.s);
    }
}

void bs_harness_loras_merge_project(Arena *a, Json *proj, const Json *cj_hl, const Json *uj_hl) {
    if (!a || !proj) return;
    Json *old_p = json_get(proj, "harnessLoras");
    if (!cj_hl || cj_hl->kind != J_OBJ) {
        if (old_p) json_obj_del(proj, "harnessLoras");
        return;
    }
    Json *out = json_new_obj(a);
    for (size_t i = 0; i < cj_hl->u.obj.len; i++) {
        const char *k = cj_hl->u.obj.items[i].key;
        const Json *v = cj_hl->u.obj.items[i].val;
        if (!v || v->kind != J_STR) continue;
        const char *uv = (uj_hl && uj_hl->kind == J_OBJ) ? json_str(uj_hl, k, NULL) : NULL;
        if (!uv || strcmp(uv, v->u.str.s) != 0) json_obj_set(a, out, k, json_new_str(a, v->u.str.s));
    }
    if (out->u.obj.len) json_obj_set(a, proj, "harnessLoras", out);
    else if (old_p) json_obj_del(proj, "harnessLoras");
}

int bs_harness_save_lora_project(const char *cwd, const char *harness, const char *adapter) {
    if (!harness || !*harness || !bs_lora_valid(adapter)) return -1;
    BsConfig cfg; config_load(&cfg, cwd, true);
    const char *cn = harness_canonical_name(&cfg, harness);
    if (!cn) { config_free(&cfg); return -1; }
    char cn_buf[64], target[PATH_MAX], cbuf[PATH_MAX];
    snprintf(cn_buf, sizeof(cn_buf), "%s", cn);
    if (cfg.project_file && cfg.project_file[0]) snprintf(target, sizeof(target), "%s", cfg.project_file);
    else {
        if (!cwd || !cwd[0]) { if (!getcwd(cbuf, sizeof(cbuf))) { config_free(&cfg); return -1; } cwd = cbuf; }
        bs_cfg_path_join(target, sizeof(target), strcmp(cwd, "/") ? cwd : "", ".bs/config.json");
        if (!target[0]) { config_free(&cfg); return -1; }
    }
    config_free(&cfg);
    Arena a; arena_init(&a, 4096);
    Json *proj = json_parse_file_obj(&a, target, BS_CFG_MAX_BYTES);
    if (!proj || proj->kind != J_OBJ) proj = json_new_obj(&a);
    Json *hl = json_get(proj, "harnessLoras");
    if (!hl || hl->kind != J_OBJ) hl = NULL;
    bool rm = is_lora_unset(adapter) || !strcasecmp(adapter, "clear");
    if (rm) {
        if (hl) {
            json_obj_del(hl, cn_buf);
            if (!hl->u.obj.len) json_obj_del(proj, "harnessLoras");
        }
    } else {
        if (!hl) { hl = json_new_obj(&a); json_obj_set(&a, proj, "harnessLoras", hl); }
        const char *val = !strcasecmp(adapter, "off") ? "none" : adapter;
        json_obj_set(&a, hl, cn_buf, json_new_str(&a, val));
    }
    int rc = bs_cfg_write_json_file(target, proj, 0600);
    arena_free(&a);
    return rc;
}

const char *bs_harness_resolve_lora_cfg(const BsConfig *cfg, const char *harness, const char *session_ovr) {
    if (!is_lora_unset(session_ovr)) return session_ovr;
    const char *mp = bs_harness_find_lora_map(cfg, harness);
    if (!is_lora_unset(mp)) return mp;
    const HarnessConfig *hc = harness_find(cfg, harness);
    if (hc && !is_lora_unset(hc->lora)) return hc->lora;
    return "";
}

const char *bs_harness_resolve_lora(const AgentSession *s) {
    if (!s) return "";
    return bs_harness_resolve_lora_cfg(&s->cfg, s->harness, s->lora_override);
}

void bs_harness_cache_ui(AgentSession *s) {
    if (!s) return;
    const HarnessConfig *hc = harness_find(&s->cfg, s->harness);
    const BsHarnessOps *ops = harness_ops_for(&s->cfg, s->harness);
    s->harness_proto = (uint8_t)ops->proto;
    snprintf(s->harness_badge, sizeof(s->harness_badge), "%.31s", (hc && hc->ui_badge && hc->ui_badge[0]) ? hc->ui_badge : (s->harness[0] ? s->harness : "native"));
    int def_ci = ops->proto == HARNESS_PROTO_PI_RPC ? C_CYAN : ops->proto == HARNESS_PROTO_CODEX_RPC ? C_MAGENTA : ops->proto == HARNESS_PROTO_JSONL ? C_TEAL : C_BG_HL;
    s->harness_color = (uint8_t)harness_color_ci(hc ? hc->ui_color : NULL, def_ci);
    bool rok = false;
    uint8_t rm = (hc && hc->ui_reasoning && hc->ui_reasoning[0]) ? harness_parse_reasoning(hc->ui_reasoning, true, &rok) : REASONING_INHERIT;
    s->harness_reasoning = rok ? rm : REASONING_INHERIT;
    const char *rl = bs_harness_resolve_lora(s);
    if (is_lora_unset(rl) || is_lora_off(rl)) s->active_lora[0] = '\0';
    else snprintf(s->active_lora, sizeof(s->active_lora), "%s", rl);
    bs_model_with_lora(&s->cfg, s->provider, s->model, rl, s->effective_model, sizeof(s->effective_model));
}

static void add_lora_json_row(Arena *a, Json *arr, const BsConfig *cfg, const HarnessConfig *hc,
                              const char *act_name, const char *prov, const char *base_m, bool single) {
    const char *ml = (hc && hc->lora && hc->lora[0]) ? hc->lora : "";
    const char *ov = bs_harness_find_lora_map(cfg, hc->name);
    const char *raw_eff = bs_harness_resolve_lora_cfg(cfg, hc->name, cfg->lora_override);
    const char *eff = (is_lora_unset(raw_eff) || is_lora_off(raw_eff)) ? "" : raw_eff;
    char eff_m[192];
    bs_model_with_lora(cfg, prov, base_m, raw_eff, eff_m, sizeof(eff_m));
    Json *o = json_new_obj(a);
    json_obj_set(a, o, "harness", json_new_str(a, hc->name ? hc->name : ""));
    json_obj_set(a, o, "lora", json_new_str(a, ml));
    json_obj_set(a, o, "override", json_new_str(a, ov ? ov : ""));
    json_obj_set(a, o, "effective_lora", json_new_str(a, eff));
    json_obj_set(a, o, "base_model", json_new_str(a, base_m));
    json_obj_set(a, o, "effective_model", json_new_str(a, eff_m));
    json_obj_set(a, o, "active", json_new_bool(a, hc->name && !strcmp(hc->name, act_name)));
    if (single) { Buf jb; buf_init(&jb); json_write(&jb, o); printf("%s\n", jb.data); buf_free(&jb); }
    else json_arr_push(a, arr, o);
}

int harness_lora_cli(int argc, char **argv, const char *cwd) {
    bool js = false, proj = false;
    const char *pos[8]; int np = 0;
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--json")) js = true;
        else if (!strcmp(argv[i], "--project")) proj = true;
        else if (np < 8 && argv[i][0] != '-') pos[np++] = argv[i];
        else { fprintf(stderr, "Usage: bscode harness lora [harness] [adapter|none|clear|inherit] [--project] [--json]\n"); return 2; }
    }
    if (np > 2) { fprintf(stderr, "Usage: bscode harness lora [harness] [adapter|none|clear|inherit] [--project] [--json]\n"); return 2; }
    bool user_only = (np == 2 && !proj);
    BsConfig cfg; config_load(&cfg, cwd, !user_only);
    char prov[64], base_m[160];
    split_model_target(cfg.model, cfg.provider, prov, sizeof(prov), base_m, sizeof(base_m));
    const char *act = harness_canonical_name(&cfg, cfg.harness);
    char act_buf[64], cn_buf[64];
    snprintf(act_buf, sizeof(act_buf), "%s", act ? act : "native");
    if (np == 2) {
        const char *cn = harness_canonical_name(&cfg, pos[0]);
        if (!cn) { fprintf(stderr, "bscode: unknown harness %s\n", pos[0]); config_free(&cfg); return 2; }
        if (!bs_lora_valid(pos[1])) { fprintf(stderr, "bscode: invalid lora adapter %s\n", pos[1]); config_free(&cfg); return 2; }
        snprintf(cn_buf, sizeof(cn_buf), "%s", cn);
        int rc = proj ? bs_harness_save_lora_project(cwd, cn_buf, pos[1])
                      : (bs_harness_set_lora_map(&cfg, cn_buf, pos[1]) == 0 ? config_save_user(&cfg) : -1);
        if (rc != 0) { fprintf(stderr, "bscode: failed to save lora mapping\n"); config_free(&cfg); return 1; }
        if (proj) { config_free(&cfg); config_load(&cfg, cwd, true); }
        const HarnessConfig *hc = harness_find(&cfg, cn_buf);
        if (js) { Arena a; arena_init(&a, 2048); add_lora_json_row(&a, NULL, &cfg, hc, act_buf, prov, base_m, true); arena_free(&a); }
        else {
            bool clr = is_lora_unset(pos[1]) || !strcasecmp(pos[1], "clear");
            const char *disp = clr ? "inherit (cleared)" : (is_lora_off(pos[1]) ? "none (off)" : pos[1]);
            printf("%s lora: %s (%s)\n", cn_buf, disp, proj ? "project" : "user");
        }
        config_free(&cfg); return 0;
    }
    if (np == 1) {
        const char *cn = harness_canonical_name(&cfg, pos[0]);
        if (!cn) { fprintf(stderr, "bscode: unknown harness %s\n", pos[0]); config_free(&cfg); return 2; }
        const HarnessConfig *hc = harness_find(&cfg, cn);
        if (js) { Arena a; arena_init(&a, 2048); add_lora_json_row(&a, NULL, &cfg, hc, act_buf, prov, base_m, true); arena_free(&a); }
        else {
            const char *raw_eff = bs_harness_resolve_lora_cfg(&cfg, cn, cfg.lora_override);
            char eff_m[192]; bs_model_with_lora(&cfg, prov, base_m, raw_eff, eff_m, sizeof(eff_m));
            const char *disp = is_lora_unset(raw_eff) ? "none" : (is_lora_off(raw_eff) ? "none (off)" : raw_eff);
            printf("%s: %s (%s)\n", cn, disp, eff_m);
        }
        config_free(&cfg); return 0;
    }
    const HarnessConfig *list[64]; size_t n = harness_list_configs(&cfg, list, 64);
    if (js) {
        Arena a; arena_init(&a, 4096); Json *arr = json_new_arr(&a);
        for (size_t i = 0; i < n; i++) add_lora_json_row(&a, arr, &cfg, list[i], act_buf, prov, base_m, false);
        Buf jb; buf_init(&jb); json_write(&jb, arr); printf("%s\n", jb.data); buf_free(&jb); arena_free(&a);
    } else {
        for (size_t i = 0; i < n; i++) {
            const char *raw_eff = bs_harness_resolve_lora_cfg(&cfg, list[i]->name, cfg.lora_override);
            char eff_m[192]; bs_model_with_lora(&cfg, prov, base_m, raw_eff, eff_m, sizeof(eff_m));
            const char *disp = is_lora_unset(raw_eff) ? "none" : (is_lora_off(raw_eff) ? "none (off)" : raw_eff);
            printf("%c %-12s lora=%-16s model=%s\n", !strcmp(list[i]->name, act_buf) ? '*' : ' ', list[i]->name, disp, eff_m);
        }
    }
    config_free(&cfg); return 0;
}
