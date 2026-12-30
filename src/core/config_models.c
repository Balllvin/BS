#include "bs_agent.h"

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

static bool ends_with(const char *s, const char *sfx) { size_t sl = strlen(s), xl = strlen(sfx); return sl >= xl && !memcmp(s + sl - xl, sfx, xl); }

static const PresetDef *find_preset(const char *name) { if (!name) return NULL; char b[64]; bs_cfg_lower_trim(name, b, sizeof(b)); for (size_t i = 0; i < 7; i++) if (!strcmp(PRESETS[i].name, b)) return &PRESETS[i]; return NULL; }
const char *provider_preset_base(const char *name) { const PresetDef *d = find_preset(name); return d ? d->base_url : NULL; }
const char *provider_preset_env(const char *name)  { const PresetDef *d = find_preset(name); return d ? d->env_key : NULL; }
const char *provider_preset_api(const char *name)  { const PresetDef *d = find_preset(name); return d ? d->api : NULL; }
void split_model_target(const char *spec, const char *default_prov, char *out_prov, size_t pcap, char *out_model, size_t mcap) {
    const char *dp = (default_prov && *default_prov) ? default_prov : "openrouter", *col = spec ? strchr(spec, ':') : NULL;
    if (col && col != spec && col[1] && !memchr(spec, '/', (size_t)(col - spec)) && (size_t)(col - spec) < 64) {
        char p[64]; size_t pl = (size_t)(col - spec); memcpy(p, spec, pl); p[pl] = '\0'; const char *m = col + 1;
        bool known = !strcmp(p, "openrouter") || !strcmp(p, dp) || find_preset(p);
        bool tag = bs_cfg_in3(m, "free", "nitro", "floor") || bs_cfg_in3(m, "exacto", "online", "latest") || (isdigit((unsigned char)m[0]) && strchr(m, 'b'));
        if (known || (!tag && !strcmp(dp, "openrouter"))) { if (out_prov && pcap) snprintf(out_prov, pcap, "%s", p); if (out_model && mcap) snprintf(out_model, mcap, "%s", m); return; }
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
    char cid[256], v[16]; catalog_id_into(model, cid, sizeof(cid)); bs_cfg_lower_trim(variant, v, sizeof(v));
    const char *lc = strrchr(cid, ':'), *ls = strrchr(cid, '/');
    if (!provider || strcmp(provider, "openrouter") || !v[0] || strcmp(cid, model) || (lc && (!ls || lc > ls)) || !bs_cfg_in3(v, "nitro", "floor", "exacto")) snprintf(out, cap, "%s", model);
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
static bool match_localhost_provider_model(const BsConfig *cfg, const ProviderConfig *pc, const char *raw_spec, const char *base,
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
    char broot[192]; bs_model_base_root(cfg, pc->name, base, broot, sizeof(broot));
    if (broot[0] && strcmp(broot, base) != 0) for (size_t j = 0; j < pc->n_models; j++) {
        const char *m = pc->models[j]; if (!m || !*m) continue;
        if (!strcasecmp(strip_local_prefix(m), broot)) {
            if (out_prov && pcap) snprintf(out_prov, pcap, "%s", pc->name);
            if (out_model && mcap) snprintf(out_model, mcap, "%s%s", m, base + strlen(broot));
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
        if (match_localhost_provider_model(cfg, pc, rest, rest + 9, out_prov, pcap, out_model, mcap)) return true;
        if (out_prov && pcap) snprintf(out_prov, pcap, "%s", pc->name);
        if (out_model && mcap) snprintf(out_model, mcap, "%s", rest + 9);
        return true;
    }
    if (strncasecmp(spec, "balllvin/", 9) != 0 || !spec[9]) return false;
    const char *base = spec + 9;
    if (cfg->provider && is_localhost_provider(cfg, cfg->provider)) {
        const ProviderConfig *pc = config_find_provider(cfg, cfg->provider);
        if (match_localhost_provider_model(cfg, pc, spec, base, out_prov, pcap, out_model, mcap)) return true;
    }
    for (size_t i = 0; i < cfg->n_providers; i++) {
        const ProviderConfig *pc = &cfg->providers[i];
        if (!is_localhost_provider(cfg, pc->name)) continue;
        if (match_localhost_provider_model(cfg, pc, spec, base, out_prov, pcap, out_model, mcap)) return true;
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

typedef struct { char *id; size_t ctx; bool vision, pdf, free; char levels[8][16]; size_t n_levels; } OrModelEntry;
static pthread_mutex_t g_or_mu = PTHREAD_MUTEX_INITIALIZER;
static OrModelEntry *g_or = NULL; static size_t g_or_n = 0; static time_t g_or_mtime = 0; static off_t g_or_size = -1;
static char g_or_path[PATH_MAX] = "";

typedef struct { char id[256]; size_t ctx; bool vision, pdf; char levels[8][16]; size_t n_levels; } LocalModelCap;
typedef struct { char url[512]; uint64_t fetched_ms; LocalModelCap *models; size_t n_models; } LocalProvCache;
static pthread_mutex_t g_loc_mu = PTHREAD_MUTEX_INITIALIZER;
static LocalProvCache g_loc_cache[8];
static size_t g_loc_cache_next = 0;
#define LOCAL_PROBE_TTL_MS 30000ULL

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
                if (g_or) for (size_t i = 0; i < arr->u.arr.len; i++) {
                    const Json *it = arr->u.arr.items[i]; const char *id = json_str(it, "id", NULL); if (!id) continue;
                    OrModelEntry *e = &g_or[g_or_n++]; e->id = bs_strdup(id); e->ctx = (size_t)json_i64(it, "context", 0); e->vision = json_bool(it, "vision", false); e->pdf = json_bool(it, "pdf", false); e->free = json_bool(it, "free", false);
                    const Json *rf = json_get(it, "reasoning"), *ro = json_get(rf, "reasoning"); if (!ro && rf && rf->kind == J_OBJ) ro = rf;
                    const Json *se = json_get(ro, "supported_efforts"); bool mand = json_bool(ro, "mandatory", false);
                    for (size_t k = 0; se && se->kind == J_ARR && k < 8; k++) if (k || !mand) { const char *gw = k ? bs_cfg_efforts[k] : "none"; for (size_t j = 0; j < se->u.arr.len; j++) if (se->u.arr.items[j]->kind == J_STR && !strcmp(se->u.arr.items[j]->u.str.s, gw)) { snprintf(e->levels[e->n_levels++], 16, "%s", bs_cfg_efforts[k]); break; } }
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
static bool json_arr_has_str(const Json *arr, const char *s) {
    if (!arr || arr->kind != J_ARR || !s) return false;
    for (size_t i = 0; i < arr->u.arr.len; i++)
        if (arr->u.arr.items[i] && arr->u.arr.items[i]->kind == J_STR && !strcmp(arr->u.arr.items[i]->u.str.s, s)) return true;
    return false;
}
static bool match_local_caps_locked(const LocalProvCache *slot, const char *model, LocalModelCap *out) {
    const char *m_base = strip_local_prefix(model);
    for (size_t i = 0; i < slot->n_models; i++) {
        const LocalModelCap *mc = &slot->models[i];
        if (!strcmp(mc->id, model) || !strcmp(strip_local_prefix(mc->id), m_base) || !strcasecmp(strip_local_prefix(mc->id), m_base)) {
            if (out) *out = *mc;
            return true;
        }
    }
    return false;
}
static void free_local_caps(LocalModelCap *caps, size_t n) {
    (void)n;
    free(caps);
}
static bool probe_local_model_caps(const BsConfig *cfg, const char *provider, const char *model, LocalModelCap *out) {
    if (!cfg || !provider || !model || !*model || !is_localhost_provider(cfg, provider)) return false;
    const ProviderConfig *pc = config_find_provider(cfg, provider);
    if (pc && pc->has_tunnel) return false;
    char base[512]; base_url_for_provider(cfg, provider, base, sizeof(base));
    size_t bl = strlen(base);
    while (bl > 0 && base[bl - 1] == '/') base[--bl] = '\0';
    if (!base[0]) return false;

    uint64_t now = now_ms();
    pthread_mutex_lock(&g_loc_mu);
    for (size_t i = 0; i < 8; i++) {
        if (g_loc_cache[i].url[0] && !strcmp(g_loc_cache[i].url, base) && now - g_loc_cache[i].fetched_ms < LOCAL_PROBE_TTL_MS) {
            bool hit = match_local_caps_locked(&g_loc_cache[i], model, out);
            pthread_mutex_unlock(&g_loc_mu);
            return hit;
        }
    }
    pthread_mutex_unlock(&g_loc_mu);

    char murl[544], auth[1024]; snprintf(murl, sizeof(murl), "%s/models", base);
    char *lkey = get_api_key(cfg, provider); size_t nh = 0;
    HttpHeader *hdrs = (HttpHeader *)calloc(1 + (pc ? pc->n_headers : 0), sizeof(HttpHeader));
    if (hdrs) { if (lkey && *lkey) { snprintf(auth, sizeof(auth), "Bearer %s", lkey); hdrs[nh++] = (HttpHeader){ "Authorization", auth }; } for (size_t i = 0; pc && i < pc->n_headers; i++) hdrs[nh++] = pc->headers[i]; }
    HttpResponse resp; memset(&resp, 0, sizeof(resp));
    LocalModelCap *parsed = NULL; size_t nparsed = 0;
    int hrc = http_request("GET", murl, hdrs, nh, NULL, 0, NULL, 300, &resp);
    free(hdrs); free(lkey);
    if (hrc == 0 && resp.status >= 200 && resp.status < 300 && resp.body.data && resp.body.len) {
        Arena a; arena_init(&a, 8192);
        Json *doc = json_parse(&a, resp.body.data, resp.body.len, NULL, 0);
        const Json *arr = json_get(doc, "data");
        if (!arr || arr->kind != J_ARR) arr = json_get(doc, "models");
        if (arr && arr->kind == J_ARR && arr->u.arr.len > 0) {
            parsed = (LocalModelCap *)calloc(arr->u.arr.len, sizeof(LocalModelCap));
            if (parsed) for (size_t i = 0; i < arr->u.arr.len; i++) {
                const Json *it = arr->u.arr.items[i];
                const char *id = json_str(it, "id", NULL);
                if (!id || !*id) id = json_str(it, "name", NULL);
                if (!id || !*id) continue;
                LocalModelCap *mc = &parsed[nparsed++];
                snprintf(mc->id, sizeof(mc->id), "%s", id);
                int64_t cw = json_i64(it, "context_length", 0);
                if (cw <= 0) cw = json_i64(it, "max_model_len", 0);
                if (cw <= 0) cw = json_i64(it, "max_context", 0);
                if (cw > 0) mc->ctx = (size_t)cw;
                mc->vision = json_bool(it, "vision", false);
                const Json *mods = json_get(it, "input_modalities");
                for (size_t j = 0; mods && mods->kind == J_ARR && j < mods->u.arr.len; j++) {
                    if (!mods->u.arr.items[j] || mods->u.arr.items[j]->kind != J_STR) continue;
                    const char *ms = mods->u.arr.items[j]->u.str.s;
                    if (!strcmp(ms, "image")) mc->vision = true;
                    else if (!strcmp(ms, "pdf") || !strcmp(ms, "file")) mc->pdf = true;
                }
                const Json *ro = json_get(it, "reasoning");
                const Json *ef = json_get(ro, "efforts");
                if (!ef || ef->kind != J_ARR) ef = json_get(ro, "supported_efforts");
                for (size_t k = 0; ef && ef->kind == J_ARR && k < 8; k++) {
                    const char *gw = k ? bs_cfg_efforts[k] : "none";
                    if (json_arr_has_str(ef, bs_cfg_efforts[k]) || (k == 0 && json_arr_has_str(ef, gw)))
                        snprintf(mc->levels[mc->n_levels++], 16, "%s", bs_cfg_efforts[k]);
                }
            }
        }
        arena_free(&a);
    }
    http_response_free(&resp);

    pthread_mutex_lock(&g_loc_mu);
    size_t slot_idx = 8;
    for (size_t i = 0; i < 8; i++) if (g_loc_cache[i].url[0] && !strcmp(g_loc_cache[i].url, base)) { slot_idx = i; break; }
    if (slot_idx == 8) {
        for (size_t i = 0; i < 8; i++) if (!g_loc_cache[i].url[0]) { slot_idx = i; break; }
        if (slot_idx == 8) slot_idx = g_loc_cache_next++ % 8;
    }
    LocalProvCache *slot = &g_loc_cache[slot_idx];
    free_local_caps(slot->models, slot->n_models);
    snprintf(slot->url, sizeof(slot->url), "%s", base);
    slot->fetched_ms = now_ms();
    slot->models = parsed;
    slot->n_models = nparsed;
    bool hit = match_local_caps_locked(slot, model, out);
    pthread_mutex_unlock(&g_loc_mu);
    return hit;
}
static bool model_base_fb(const BsConfig *cfg, const char *provider, const char *model, char root[192]) {
    bs_model_base_root(cfg, provider, model, root, 192);
    return root[0] && model && strcmp(root, model) != 0;
}
bool resolve_local_wire_model(const BsConfig *cfg, const char *provider, const char *model, char *out, size_t cap) {
    if (!out || !cap) return false;
    LocalModelCap lc;
    if (probe_local_model_caps(cfg, provider, model, &lc) && lc.id[0]) { snprintf(out, cap, "%s", lc.id); return true; }
    char root[192], lc_root[192];
    if (model_base_fb(cfg, provider, model, root) && probe_local_model_caps(cfg, provider, root, &lc) && lc.id[0]) {
        bs_model_base_root(cfg, provider, lc.id, lc_root, sizeof(lc_root));
        if (!strcmp(lc_root, lc.id)) { snprintf(out, cap, "%s%s", lc.id, model + strlen(root)); return true; }
    }
    return false;
}

size_t context_window_for(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return 262144;
    int64_t cw = prov_raw_i64(cfg, provider, "contextWindows", model); if (cw > 0) return (size_t)cw;
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid); size_t c = oe ? oe->ctx : 0; pthread_mutex_unlock(&g_or_mu); if (c > 0) return c; else { const CuratedModel *cm = find_curated(cid); if (cm) return cm->ctx; } }
    LocalModelCap lc;
    if (probe_local_model_caps(cfg, provider, model, &lc) && lc.ctx > 0) return lc.ctx;
    char root[192]; if (model_base_fb(cfg, provider, model, root)) return context_window_for(cfg, provider, root);
    return 262144;
}
size_t max_tokens_for(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return 32768;
    int64_t mt = prov_raw_i64(cfg, provider, "maxTokens", model); if (mt > 0) return (size_t)mt;
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); const CuratedModel *cm = find_curated(cid); if (cm) return cm->max_tok; }
    char root[192]; if (model_base_fb(cfg, provider, model, root)) return max_tokens_for(cfg, provider, root);
    return 32768;
}
bool model_supports_vision(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return false;
    if (!provider || !strcmp(provider, "openrouter")) { char cid[256]; catalog_id_into(model, cid, sizeof(cid)); pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid); bool hit = oe != NULL, vis = oe ? oe->vision : false; pthread_mutex_unlock(&g_or_mu); if (hit) return vis; else { const CuratedModel *cm = find_curated(cid); return cm ? cm->vision : false; } }
    Arena a; arena_init(&a, 2048); Json *pj = parse_prov_raw(&a, cfg, provider);
    bool res = json_arr_has_str(json_get(pj, "vision"), model) || json_arr_has_str(json_get(json_get(pj, "inputModalities"), model), "image");
    arena_free(&a); if (res) return true;
    LocalModelCap lc; if (probe_local_model_caps(cfg, provider, model, &lc) && lc.vision) return true;
    char root[192]; return model_base_fb(cfg, provider, model, root) && model_supports_vision(cfg, provider, root);
}
bool model_supports_pdf(const BsConfig *cfg, const char *provider, const char *model) {
    if (!model) return false;
    if (!provider || !strcmp(provider, "openrouter")) {
        char cid[256]; catalog_id_into(model, cid, sizeof(cid));
        pthread_mutex_lock(&g_or_mu); const OrModelEntry *oe = find_or_cached_locked(cid); bool pdf = oe ? oe->pdf : false; pthread_mutex_unlock(&g_or_mu);
        return pdf;
    }
    Arena a; arena_init(&a, 2048); Json *pj = parse_prov_raw(&a, cfg, provider);
    const Json *im = json_get(json_get(pj, "inputModalities"), model);
    bool res = json_arr_has_str(json_get(pj, "pdf"), model) || json_arr_has_str(im, "pdf") || json_arr_has_str(im, "file");
    arena_free(&a); if (res) return true;
    LocalModelCap lc; if (probe_local_model_caps(cfg, provider, model, &lc) && lc.pdf) return true;
    char root[192]; return model_base_fb(cfg, provider, model, root) && model_supports_pdf(cfg, provider, root);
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
    bool has_eff[8] = { false };
    Arena a; arena_init(&a, 2048); Json *pj = parse_prov_raw(&a, cfg, provider);
    const Json *rl = json_get(json_get(pj, "reasoningLevels"), model), *ra = json_get(pj, "reasoning");
    if (rl && rl->kind == J_ARR && rl->u.arr.len) {
        for (size_t i = 0; i < 8; i++)
            if (json_arr_has_str(rl, bs_cfg_efforts[i]) || (i == 0 && json_arr_has_str(rl, "none"))) has_eff[i] = true;
    } else if (json_arr_has_str(ra, model)) {
        for (size_t j = 1; j <= 4; j++) has_eff[j] = true;
    }
    arena_free(&a);
    LocalModelCap lc;
    if (probe_local_model_caps(cfg, provider, model, &lc)) {
        for (size_t i = 0; i < 8; i++) for (size_t j = 0; j < lc.n_levels; j++) if (!strcmp(lc.levels[j], bs_cfg_efforts[i])) { has_eff[i] = true; break; }
    }
    for (size_t i = 0; i < 8 && n < max_out; i++) if (has_eff[i]) snprintf(out[n++], 16, "%s", bs_cfg_efforts[i]);
    char root[192]; if (!n && model_base_fb(cfg, provider, model, root)) return model_reasoning_levels(cfg, provider, root, out, max_out);
    return n;
}
int fetch_openrouter_models(const char *key, bool free_only, bool vision_only, Buf *out_json) {
    char auth[1024]; HttpHeader hdrs[1]; size_t nh = 0;
    if (key && *key) { snprintf(auth, sizeof(auth), "Bearer %s", key); hdrs[0].name = "Authorization"; hdrs[0].value = auth; nh = 1; }
    HttpResponse resp; memset(&resp, 0, sizeof(resp));
    if (http_request("GET", BS_OPENROUTER_BASE "/models", hdrs, nh, NULL, 0, NULL, 10000, &resp) != 0 || resp.status < 200 || resp.status >= 300) { http_response_free(&resp); return -1; }
    Arena a; arena_init(&a, 32768); const Json *arr = json_get(json_parse(&a, resp.body.data ? resp.body.data : "", resp.body.len, NULL, 0), "data"); http_response_free(&resp);
    if (!arr || arr->kind != J_ARR) { arena_free(&a); return -1; }
    Json *cache_arr = json_new_arr(&a), *filt_arr = json_new_arr(&a);
    for (size_t i = 0; i < arr->u.arr.len; i++) {
        const Json *it = arr->u.arr.items[i]; const char *id = json_str(it, "id", NULL); if (!id) continue;
        bool vis = false, pdf = false, tools = false, rparam = false, is_free = ends_with(id, ":free");
        const Json *mods = json_get(json_get(it, "architecture"), "input_modalities"), *sp = json_get(it, "supported_parameters");
        for (size_t j = 0; mods && mods->kind == J_ARR && j < mods->u.arr.len; j++) if (mods->u.arr.items[j]->kind == J_STR) {
            const char *ms = mods->u.arr.items[j]->u.str.s;
            if (!strcmp(ms, "image")) vis = true;
            else if (!strcmp(ms, "file") || !strcmp(ms, "pdf")) pdf = true;
        }
        for (size_t j = 0; sp && sp->kind == J_ARR && j < sp->u.arr.len; j++) if (sp->u.arr.items[j]->kind == J_STR) { const char *ps = sp->u.arr.items[j]->u.str.s; if (!strcmp(ps, "tools")) tools = true; if (bs_cfg_in3(ps, "reasoning", "include_reasoning", "reasoning_effort")) rparam = true; }
        Json *row = json_new_obj(&a), *rf = json_new_obj(&a), *ro = json_get(it, "reasoning");
        json_obj_set(&a, row, "id", json_new_str(&a, id)); json_obj_set(&a, row, "context", json_new_num(&a, json_num(it, "context_length", 0)));
        json_obj_set(&a, row, "vision", json_new_bool(&a, vis)); json_obj_set(&a, row, "pdf", json_new_bool(&a, pdf)); json_obj_set(&a, row, "tools", json_new_bool(&a, tools)); json_obj_set(&a, row, "free", json_new_bool(&a, is_free));
        if (ro && ro->kind == J_OBJ) json_obj_set(&a, rf, "reasoning", ro);
        json_obj_set(&a, rf, "param", json_new_bool(&a, rparam)); json_obj_set(&a, row, "reasoning", rf); json_arr_push(&a, cache_arr, row);
        if ((!free_only || is_free) && (!vision_only || vis)) json_arr_push(&a, filt_arr, row);
    }
    Json *doc = json_new_obj(&a); json_obj_set(&a, doc, "at", json_new_num(&a, (double)now_ms())); json_obj_set(&a, doc, "v", json_new_num(&a, 2)); json_obj_set(&a, doc, "models", cache_arr);
    bs_ensure_home(); BsPaths p; bs_paths_get(&p); bs_cfg_write_json_file(p.model_cache, doc, 0600);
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
static void catalog_push_model(CatalogModel **items, size_t *n, size_t *cap, const char *prov, const char *id, size_t ctx, bool vision, bool pdf, bool paid) {
    if (!id || !*id) return;
    if (*n == *cap) { *cap = *cap ? *cap * 2 : 64; *items = (CatalogModel *)realloc(*items, *cap * sizeof(CatalogModel)); }
    (*items)[(*n)++] = (CatalogModel){ bs_strdup(prov), bs_strdup(id), ctx, vision, pdf, paid };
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
                catalog_push_model(out_items, out_n, &cap, prov, CURATED[i].id, CURATED[i].ctx, CURATED[i].vision, false, CURATED[i].paid);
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
                                       oe ? oe->pdf : false,
                                       oe ? !oe->free : !ends_with(id, ":free"));
                }
            }
            for (size_t i = 0; i < g_or_n; i++) {
                if (!catalog_has_model(*out_items, p_start, *out_n, g_or[i].id))
                    catalog_push_model(out_items, out_n, &cap, prov, g_or[i].id, g_or[i].ctx, g_or[i].vision, g_or[i].pdf, !g_or[i].free);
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
                                       model_supports_vision(cfg, prov, id),
                                       model_supports_pdf(cfg, prov, id), false);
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
            char path[PATH_MAX]; bs_cfg_path_join(path, sizeof(path), dir, ent->d_name); struct stat st;
            if (path[0] && lstat(path, &st) == 0) { if (S_ISDIR(st.st_mode)) { sweep_dir_older(path, cutoff); rmdir(path); } else if (S_ISREG(st.st_mode) && st.st_mtime < cutoff) unlink(path); }
        }
    }
    closedir(dp);
}
void sweep_kv_cache(uint64_t ttl_hours) {
    if (!ttl_hours) return; else { time_t now = time(NULL); uint64_t secs = ttl_hours > (UINT64_MAX / 3600ULL) ? UINT64_MAX : ttl_hours * 3600ULL; if ((uint64_t)now > secs) { time_t cutoff = (time_t)((uint64_t)now - secs); BsPaths p; bs_paths_get(&p); sweep_dir_older(p.kv_cache, cutoff); sweep_dir_older(p.kv_cache_splash, cutoff); } }
}
