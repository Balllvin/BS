#include "bs_agent.h"
#include <arpa/inet.h>

typedef struct { int block_idx; size_t tc_idx; } AnthMap;
typedef struct { Buf name, args; } OaBuf;

typedef struct {
    bool is_anthropic, has_server_ttft, has_server_tps;
    Arena arena;
    double start_mono_ms, first_tok_mono_ms;
    uint64_t tokens_seen;
    Buf text_tail, think_tail;
    AnthMap *amap; size_t n_amap, cap_amap;
    OaBuf *oa; size_t n_oa, cap_oa;
    llm_delta_cb delta_cb;
    void *delta_ctx;
    ChatResponse *out;
} SseCtx;

/* ---------- URL, Error & Arena Helpers ---------- */

static double llm_mono_ms(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6; }

static void llm_arena_reset(Arena *a) {
    if (!a || !a->head) return;
    for (ArenaBlock *blk = a->head->next, *nxt; blk; blk = nxt) { nxt = blk->next; free(blk); }
    a->head->next = NULL; a->head->used = 0;
}

static bool ends_with_ci(const char *s, size_t len, const char *suf) {
    size_t slen = strlen(suf); return len >= slen && !strncasecmp(s + len - slen, suf, slen);
}

static bool extract_http_host(const char *url, char *out, size_t cap) {
    if (!url || !cap) return false;
    const char *p = !strncasecmp(url, "http://", 7) ? url + 7 : !strncasecmp(url, "https://", 8) ? url + 8 : NULL;
    if (!p) return false;
    const char *end = p + strcspn(p, "/?#"), *at = memchr(p, '@', (size_t)(end - p));
    if (at) p = at + 1;
    const char *hs = p, *he = end;
    if (p < end && *p == '[') { hs = p + 1; he = memchr(hs, ']', (size_t)(end - hs)); if (!he) return false; }
    else if (p < end) { const char *col = memchr(p, ':', (size_t)(end - p)); if (col) he = col; }
    size_t n = (size_t)(he - hs); if (!n || n >= cap) return false;
    for (size_t i = 0; i < n; i++) out[i] = (char)tolower((unsigned char)hs[i]);
    out[n] = '\0'; return true;
}

bool is_loopback_url(const char *url) {
    char h[256]; if (!extract_http_host(url, h, sizeof(h))) return false;
    return !strcmp(h, "127.0.0.1") || !strcmp(h, "localhost") || !strcmp(h, "::1") ||
           !strcmp(h, "0:0:0:0:0:0:0:1") || ends_with_ci(h, strlen(h), ".localhost");
}

bool is_private_peer_url(const char *url) {
    if (is_loopback_url(url)) return true;
    char h[256]; if (!extract_http_host(url, h, sizeof(h))) return false;
    size_t len = strlen(h);
    if (ends_with_ci(h, len, ".local") || ends_with_ci(h, len, ".home") || ends_with_ci(h, len, ".ts.net")) return true;
    struct in_addr addr; if (inet_pton(AF_INET, h, &addr) != 1) return false;
    const uint8_t *o = (const uint8_t *)&addr.s_addr;
    return o[0] == 10 || (o[0] == 172 && o[1] >= 16 && o[1] <= 31) ||
           (o[0] == 192 && o[1] == 168) || (o[0] == 100 && o[1] >= 64 && o[1] <= 127) || o[0] == 127;
}

const char *llm_error_code_str(LlmErrorCode c) {
    static const char *const names[] = {
        "OK", "PAYMENT_REQUIRED", "RATE_LIMITED", "DAILY_FREE_LIMIT", "AUTH_FAILED",
        "MODEL_NOT_FOUND", "PROVIDER_ERROR", "MODEL_ERROR", "ALL_MODELS_FAILED",
        "MAX_STEPS", "REPEATED_TOOL_CALL", "INTERRUPTED", "NO_IMAGE_INPUT", "context window exceeded"
    };
    return (c >= 0 && (size_t)c < sizeof(names) / sizeof(names[0])) ? names[c] : "MODEL_ERROR";
}

void chat_response_free(ChatResponse *r) {
    if (!r) return;
    buf_free(&r->text); buf_free(&r->thinking);
    for (size_t i = 0; i < r->n_tool_calls; i++) { free(r->tool_calls[i].id); free(r->tool_calls[i].name); free(r->tool_calls[i].arguments); }
    free(r->tool_calls); memset(r, 0, sizeof(*r));
}

/* ---------- SSE Delta, Tool-Call & Stats Accumulators ---------- */

static bool has_repetition_loop(const char *b, size_t n) {
    for (size_t p = 24; p <= 120 && p * 4 <= n; p++)
        if (!memcmp(b + n - p, b + n - 2 * p, p) && !memcmp(b + n - 2 * p, b + n - 3 * p, p)) return true;
    return false;
}

static void emit_piece(SseCtx *c, bool is_think, const char *s, size_t len) {
    if (!s || !len) return;
    buf_push(is_think ? &c->out->thinking : &c->out->text, s, len);
    double now = llm_mono_ms();
    if (c->first_tok_mono_ms <= 0.0) {
        c->first_tok_mono_ms = now;
        if (!c->has_server_ttft) { c->out->stats.ttft_ms = now - c->start_mono_ms; c->out->stats.has_stats = true; }
    }
    c->tokens_seen++;
    double elapsed_s = (now - c->first_tok_mono_ms) / 1000.0;
    if (!c->has_server_tps && elapsed_s > 0.05 && c->tokens_seen > 1) {
        c->out->stats.decode_tok_s = round(((double)(c->tokens_seen - 1) / elapsed_s) * 10.0) / 10.0;
        c->out->stats.has_stats = true;
    }
    Buf *tail = is_think ? &c->think_tail : &c->text_tail;
    buf_push(tail, s, len);
    if (tail->len > 4096) {
        size_t cut = tail->len - 1600;
        while (cut < tail->len && ((unsigned char)tail->data[cut] & 0xC0) == 0x80) cut++;
        memmove(tail->data, tail->data + cut, tail->len - cut);
        tail->len -= cut; tail->data[tail->len] = '\0';
    }
    if ((c->tokens_seen & 15) == 0 && tail->len >= 240 && has_repetition_loop(tail->data, tail->len)) c->out->loop_broken = true;
    if (c->delta_cb) c->delta_cb(is_think ? "thinking" : "delta", s, NULL, c->delta_ctx);
}

static ToolCall *ensure_tool_slot(SseCtx *c, size_t idx, OaBuf **out_oa) {
    ChatResponse *r = c->out;
    if (idx >= r->n_tool_calls) {
        size_t new_n = idx + 1; ToolCall *tc = (ToolCall *)realloc(r->tool_calls, new_n * sizeof(ToolCall));
        if (!tc) abort();
        for (size_t i = r->n_tool_calls; i < new_n; i++) {
            char def_id[32]; snprintf(def_id, sizeof(def_id), "call_%zu", i);
            tc[i] = (ToolCall){ bs_strdup(def_id), bs_strdup(""), bs_strdup("") };
        }
        r->tool_calls = tc; r->n_tool_calls = new_n;
    }
    if (idx >= c->n_oa) {
        size_t new_n = idx + 1;
        if (new_n > c->cap_oa) {
            size_t nc = c->cap_oa ? c->cap_oa * 2 : 8; while (nc < new_n) nc *= 2;
            c->oa = (OaBuf *)realloc(c->oa, nc * sizeof(OaBuf)); if (!c->oa) abort(); c->cap_oa = nc;
        }
        for (size_t i = c->n_oa; i < new_n; i++) { buf_init(&c->oa[i].name); buf_init(&c->oa[i].args); }
        c->n_oa = new_n;
    }
    if (out_oa) *out_oa = &c->oa[idx];
    return &r->tool_calls[idx];
}

static AnthMap *find_amap(SseCtx *c, int block_idx, bool create) {
    for (size_t i = 0; i < c->n_amap; i++) if (c->amap[i].block_idx == block_idx) return &c->amap[i];
    if (!create) return NULL;
    if (c->n_amap == c->cap_amap) {
        c->cap_amap = c->cap_amap ? c->cap_amap * 2 : 8;
        c->amap = (AnthMap *)realloc(c->amap, c->cap_amap * sizeof(AnthMap)); if (!c->amap) abort();
    }
    size_t tc_idx = c->out->n_tool_calls; (void)ensure_tool_slot(c, tc_idx, NULL);
    AnthMap *m = &c->amap[c->n_amap++]; m->block_idx = block_idx; m->tc_idx = tc_idx; return m;
}

static void handle_openai_json(SseCtx *c, const Json *v) {
    Json *choices = json_get(v, "choices"); if (!choices || choices->kind != J_ARR) return;
    for (size_t i = 0; i < choices->u.arr.len; i++) {
        Json *ch = choices->u.arr.items[i], *delta = json_get(ch, "delta");
        const char *fr = json_str(ch, "finish_reason", NULL);
        if (fr && fr[0]) snprintf(c->out->finish_reason, sizeof(c->out->finish_reason), "%s", fr);
        if (!delta || delta->kind != J_OBJ) continue;
        static const char *const flds[3] = { "reasoning_content", "reasoning", "content" };
        for (int f = 0; f < 3; f++) { Json *sv = json_get(delta, flds[f]); if (sv && sv->kind == J_STR) emit_piece(c, f < 2, sv->u.str.s, sv->u.str.len); }
        Json *tcs = json_get(delta, "tool_calls"); if (!tcs || tcs->kind != J_ARR) continue;
        for (size_t j = 0; j < tcs->u.arr.len; j++) {
            Json *tc = tcs->u.arr.items[j]; int64_t idx = json_i64(tc, "index", 0); if (idx < 0 || idx > 4096) continue;
            OaBuf *ob = NULL; ToolCall *slot = ensure_tool_slot(c, (size_t)idx, &ob);
            const char *id = json_str(tc, "id", NULL); if (id && id[0]) { free(slot->id); slot->id = bs_strdup(id); }
            Json *fn = json_get(tc, "function");
            if (fn && fn->kind == J_OBJ) {
                Json *nm = json_get(fn, "name"), *ag = json_get(fn, "arguments");
                if (nm && nm->kind == J_STR && nm->u.str.len) buf_push(&ob->name, nm->u.str.s, nm->u.str.len);
                if (ag && ag->kind == J_STR && ag->u.str.len) buf_push(&ob->args, ag->u.str.s, ag->u.str.len);
            }
        }
    }
}

static void handle_anthropic_json(SseCtx *c, const Json *v) {
    const char *kind = json_str(v, "type", ""); int bidx = (int)json_i64(v, "index", 0);
    if (!strcmp(kind, "content_block_start")) {
        Json *cb = json_get(v, "content_block");
        if (cb && !strcmp(json_str(cb, "type", ""), "tool_use")) {
            AnthMap *am = find_amap(c, bidx, true); ToolCall *tc = &c->out->tool_calls[am->tc_idx];
            free(tc->id); free(tc->name); tc->id = bs_strdup(json_str(cb, "id", "call_0")); tc->name = bs_strdup(json_str(cb, "name", ""));
        }
    } else if (!strcmp(kind, "content_block_delta")) {
        Json *d = json_get(v, "delta"); const char *dt = json_str(d, "type", "");
        if (!strcmp(dt, "text_delta") || !strcmp(dt, "thinking_delta")) {
            bool is_th = (dt[1] == 'h'); Json *t = json_get(d, is_th ? "thinking" : "text");
            if (t && t->kind == J_STR) emit_piece(c, is_th, t->u.str.s, t->u.str.len);
        } else if (!strcmp(dt, "input_json_delta")) {
            Json *pj = json_get(d, "partial_json"); AnthMap *m = find_amap(c, bidx, false);
            if (m && pj && pj->kind == J_STR) buf_push(&c->oa[m->tc_idx].args, pj->u.str.s, pj->u.str.len);
        }
    } else if (!strcmp(kind, "message_delta")) {
        const char *sr = json_str(json_get(v, "delta"), "stop_reason", NULL);
        if (sr && sr[0]) snprintf(c->out->finish_reason, sizeof(c->out->finish_reason), "%s", !strcmp(sr, "tool_use") ? "tool_calls" : sr);
    }
}

static void set_u64_nz(const Json *o, const char *k1, const char *k2, uint64_t *dst, bool *flag) {
    if (!o || o->kind != J_OBJ) return;
    int64_t x = json_i64(o, k1, k2 ? json_i64(o, k2, -1) : -1);
    if (x >= 0) { if (flag) *flag = true; if (x > 0 || *dst == 0) *dst = (uint64_t)x; }
}

static void update_cached_max(const Json *o, const char *key, LiveStats *st) {
    if (!o || o->kind != J_OBJ) return;
    int64_t x = json_i64(o, key, -1);
    if (x >= 0) { st->has_stats = true; if ((uint64_t)x > st->cached_tokens) st->cached_tokens = (uint64_t)x; }
}

static void extract_stats(SseCtx *c, const Json *v) {
    LiveStats *st = &c->out->stats;
    Json *s = json_get(v, "stats"), *u = json_get(v, "usage"), *tm = json_get(v, "timings");
    if (s && s->kind == J_OBJ) {
        set_u64_nz(s, "prompt_tokens", NULL, &st->prompt_tokens, &st->has_stats);
        update_cached_max(s, "reused_tokens", st);
        set_u64_nz(s, "decode_tokens", NULL, &st->completion_tokens, &st->has_stats);
        set_u64_nz(s, "spec_accepted", NULL, &st->spec_accepted, &st->has_stats);
        set_u64_nz(s, "spec_proposed", NULL, &st->spec_proposed, &st->has_stats);
        double tps = json_num(s, "decode_tok_s", -1.0), ttft = json_num(s, "ttft_s", -1.0);
        if (tps > 0.0) { st->decode_tok_s = round(tps * 10.0) / 10.0; c->has_server_tps = st->has_stats = true; }
        if (ttft >= 0.0) { st->ttft_ms = round(ttft * 10000.0) / 10.0; c->has_server_ttft = st->has_stats = true; }
    }
    if (!u) u = json_get(json_get(v, "message"), "usage");
    if (u && u->kind == J_OBJ) {
        set_u64_nz(u, "prompt_tokens", "input_tokens", &st->prompt_tokens, &st->has_stats);
        set_u64_nz(u, "completion_tokens", "output_tokens", &st->completion_tokens, &st->has_stats);
        update_cached_max(json_get(u, "prompt_tokens_details"), "cached_tokens", st);
        update_cached_max(u, "cached_tokens", st);
        update_cached_max(u, "cache_read_input_tokens", st);
    }
    if (tm && tm->kind == J_OBJ) {
        if (!st->prompt_tokens) set_u64_nz(tm, "prompt_n", NULL, &st->prompt_tokens, &st->has_stats);
        if (!st->completion_tokens) set_u64_nz(tm, "predicted_n", NULL, &st->completion_tokens, &st->has_stats);
        update_cached_max(tm, "cache_n", st);
        double pm = json_num(tm, "prompt_ms", -1.0), ps = json_num(tm, "predicted_per_second", -1.0);
        if (pm >= 0.0) { st->ttft_ms = pm; c->has_server_ttft = st->has_stats = true; }
        if (ps > 0.0) { st->decode_tok_s = round(ps * 10.0) / 10.0; c->has_server_tps = st->has_stats = true; }
    }
    update_cached_max(json_get(json_get(v, "metrics"), "cache"), "matched_tokens", st);
    update_cached_max(json_get(v, "cache"), "matched_tokens", st);
    if (st->prompt_tokens > 0) {
        double pct = round(((double)st->cached_tokens / (double)st->prompt_tokens) * 100.0);
        st->cache_hit_pct = (pct > 100.0) ? 100.0 : pct;
    }
}

static int llm_sse_event_cb(const char *event_name, const char *data, size_t len, void *ctx) {
    SseCtx *c = (SseCtx *)ctx;
    while (len > 0 && isspace((unsigned char)*data)) { data++; len--; }
    while (len > 0 && isspace((unsigned char)data[len - 1])) len--;
    if (!len || (len == 6 && !memcmp(data, "[DONE]", 6))) return 0;
    llm_arena_reset(&c->arena);
    Json *v = json_parse(&c->arena, data, len, NULL, 0);
    if (!v || v->kind != J_OBJ) return 0;
    if (c->is_anthropic) handle_anthropic_json(c, v); else handle_openai_json(c, v);
    extract_stats(c, v);
    if (c->out->stats.has_stats && c->delta_cb) c->delta_cb("stats", NULL, &c->out->stats, c->delta_ctx);
    return c->out->loop_broken ? 1 : 0;
}

/* ---------- Zero-Clone Request Builders ---------- */

static void buf_kv_str(Buf *b, bool comma, const char *k, const char *v) {
    if (comma) buf_push_c(b, ','); buf_push_c(b, '"'); if (k) json_escape_append(b, k, strlen(k));
    buf_puts(b, "\":\""); if (v) json_escape_append(b, v, strlen(v)); buf_push_c(b, '"');
}

static bool is_nonempty_json_array(const char *s) {
    if (!s) return false; while (*s && isspace((unsigned char)*s)) s++;
    if (*s++ != '[') return false; while (*s && isspace((unsigned char)*s)) s++;
    return *s != ']' && *s != '\0';
}

static void build_openai_request(Buf *out, const char *wire_model, const char *system_prompt, char *const *history_json,
                                 size_t n_history, const char *tools_json, const char *effort, size_t max_tok, bool is_priv) {
    buf_push_c(out, '{'); buf_kv_str(out, false, "model", wire_model); buf_puts(out, ",\"messages\":[");
    bool has_msg = false;
    if (system_prompt && system_prompt[0]) { buf_puts(out, "{\"role\":\"system\""); buf_kv_str(out, true, "content", system_prompt); buf_push_c(out, '}'); has_msg = true; }
    for (size_t i = 0; i < n_history; i++) {
        if (!history_json[i] || !history_json[i][0]) continue;
        if (has_msg) buf_push_c(out, ','); buf_puts(out, history_json[i]); has_msg = true;
    }
    buf_puts(out, "],\"stream\":true,\"stream_options\":{\"include_usage\":true}");
    if (is_nonempty_json_array(tools_json)) buf_printf(out, ",\"tools\":%s,\"tool_choice\":\"auto\"", tools_json);
    if (!is_priv && max_tok > 0) buf_printf(out, ",\"max_tokens\":%zu", max_tok);
    if (effort && effort[0]) buf_kv_str(out, true, "reasoning_effort", !strcmp(effort, "off") ? "none" : effort);
    buf_push_c(out, '}');
}

static void write_anth_tools(Buf *out, Arena *a, const char *tools_json) {
    if (!is_nonempty_json_array(tools_json)) return;
    llm_arena_reset(a); Json *tarr = json_parse(a, tools_json, strlen(tools_json), NULL, 0);
    if (!tarr || tarr->kind != J_ARR || !tarr->u.arr.len) return;
    buf_puts(out, ",\"tools\":[");
    for (size_t i = 0, n = 0; i < tarr->u.arr.len; i++) {
        Json *fn = json_get(tarr->u.arr.items[i], "function"); const char *tname = fn ? json_str(fn, "name", NULL) : NULL;
        if (!tname || !tname[0]) continue;
        if (n++) buf_push_c(out, ',');
        buf_push_c(out, '{'); buf_kv_str(out, false, "name", tname); buf_kv_str(out, true, "description", json_str(fn, "description", ""));
        buf_puts(out, ",\"input_schema\":"); Json *params = json_get(fn, "parameters");
        if (params && params->kind == J_OBJ) json_write(out, params); else buf_puts(out, "{\"type\":\"object\"}");
        buf_push_c(out, '}');
    }
    buf_push_c(out, ']');
}

static void write_anth_b64_part(Buf *b, bool *ufirst, const char *kind, const char *mt, const char *data) {
    if (!*ufirst) buf_push_c(b, ',');
    *ufirst = false;
    buf_printf(b, "{\"type\":\"%s\",\"source\":{\"type\":\"base64\"", kind);
    buf_kv_str(b, true, "media_type", mt); buf_kv_str(b, true, "data", data); buf_puts(b, "}}");
}

static void write_anth_user_parts(Buf *msgs_buf, const Json *carr) {
    buf_puts(msgs_buf, "{\"role\":\"user\",\"content\":[");
    bool ufirst = true;
    for (size_t j = 0; j < carr->u.arr.len; j++) {
        Json *pt = carr->u.arr.items[j];
        const char *pt_type = json_str(pt, "type", "");
        if (!strcmp(pt_type, "text")) {
            if (!ufirst) buf_push_c(msgs_buf, ',');
            ufirst = false; buf_puts(msgs_buf, "{\"type\":\"text\"");
            buf_kv_str(msgs_buf, true, "text", json_str(pt, "text", "")); buf_push_c(msgs_buf, '}');
        } else if (!strcmp(pt_type, "image_url")) {
            const char *u = json_str(json_get(pt, "image_url"), "url", NULL);
            const char *b64m = u && !strncmp(u, "data:", 5) ? strstr(u + 5, ";base64,") : NULL;
            if (b64m) {
                char mt[64]; size_t ml = (size_t)(b64m - (u + 5)); if (ml >= sizeof(mt)) ml = sizeof(mt) - 1;
                memcpy(mt, u + 5, ml); mt[ml] = '\0';
                write_anth_b64_part(msgs_buf, &ufirst, "image", mt, b64m + 8);
            }
        } else if (!strcmp(pt_type, "file")) {
            const char *fd = json_str(json_get(pt, "file"), "file_data", NULL);
            const char *b64m = fd && !strncmp(fd, "data:application/pdf;base64,", 28) ? fd + 28 : NULL;
            if (b64m) write_anth_b64_part(msgs_buf, &ufirst, "document", "application/pdf", b64m);
        }
    }
    buf_puts(msgs_buf, "]}");
}

static void build_anthropic_request(Buf *out, Arena *a, const char *wire_model,
                                    const char *system_prompt, char *const *history_json,
                                    size_t n_history, const char *tools_json, size_t max_tok) {
    Buf sys_buf, msgs_buf; buf_init(&sys_buf); buf_init(&msgs_buf);
    if (system_prompt && system_prompt[0]) buf_puts(&sys_buf, system_prompt);
    bool has_msg = false, in_tg = false, has_tr = false;
    for (size_t i = 0; i < n_history; i++) {
        if (!history_json[i] || !history_json[i][0]) continue;
        llm_arena_reset(a);
        Json *m = json_parse(a, history_json[i], strlen(history_json[i]), NULL, 0);
        if (!m || m->kind != J_OBJ) continue;
        const char *role = json_str(m, "role", "user");
        if (!strcmp(role, "system")) {
            const char *sc = json_str(m, "content", NULL);
            if (sc && sc[0]) { if (sys_buf.len) buf_puts(&sys_buf, "\n\n"); buf_puts(&sys_buf, sc); }
            continue;
        }
        if (!strcmp(role, "tool")) {
            if (!in_tg) { if (has_msg) buf_push_c(&msgs_buf, ','); buf_puts(&msgs_buf, "{\"role\":\"user\",\"content\":["); in_tg = true; has_tr = false; }
            if (has_tr) buf_push_c(&msgs_buf, ',');
            buf_puts(&msgs_buf, "{\"type\":\"tool_result\"");
            buf_kv_str(&msgs_buf, true, "tool_use_id", json_str(m, "tool_call_id", "call_0"));
            buf_kv_str(&msgs_buf, true, "content", json_str(m, "content", ""));
            buf_push_c(&msgs_buf, '}'); has_tr = has_msg = true; continue;
        }
        if (in_tg) { buf_puts(&msgs_buf, "]}"); in_tg = false; }
        if (has_msg) buf_push_c(&msgs_buf, ',');
        has_msg = true;
        Json *tcs = json_get(m, "tool_calls");
        if (!strcmp(role, "assistant") && tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0) {
            buf_puts(&msgs_buf, "{\"role\":\"assistant\",\"content\":[");
            bool first = true; const char *txt = json_str(m, "content", NULL);
            if (txt && txt[0]) { buf_puts(&msgs_buf, "{\"type\":\"text\""); buf_kv_str(&msgs_buf, true, "text", txt); buf_push_c(&msgs_buf, '}'); first = false; }
            for (size_t j = 0; j < tcs->u.arr.len; j++) {
                Json *tc = tcs->u.arr.items[j]; if (!tc || tc->kind != J_OBJ) continue;
                if (!first) buf_push_c(&msgs_buf, ','); first = false;
                Json *fn = json_get(tc, "function");
                const char *ta = fn ? json_str(fn, "arguments", "{}") : json_str(tc, "arguments", "{}");
                Json *pa = (ta && ta[0]) ? json_parse(a, ta, strlen(ta), NULL, 0) : NULL;
                buf_puts(&msgs_buf, "{\"type\":\"tool_use\"");
                buf_kv_str(&msgs_buf, true, "id", json_str(tc, "id", "call_0"));
                buf_kv_str(&msgs_buf, true, "name", fn ? json_str(fn, "name", "") : json_str(tc, "name", ""));
                buf_puts(&msgs_buf, ",\"input\":"); if (pa && pa->kind == J_OBJ) json_write(&msgs_buf, pa); else buf_puts(&msgs_buf, "{}");
                buf_push_c(&msgs_buf, '}');
            }
            buf_puts(&msgs_buf, "]}");
        } else if (!strcmp(role, "user")) {
            Json *carr = json_get(m, "content");
            if (carr && carr->kind == J_ARR) write_anth_user_parts(&msgs_buf, carr); else buf_puts(&msgs_buf, history_json[i]);
        } else buf_puts(&msgs_buf, history_json[i]);
    }
    if (in_tg) buf_puts(&msgs_buf, "]}");
    buf_push_c(out, '{'); buf_kv_str(out, false, "model", wire_model); buf_puts(out, ",\"messages\":[");
    if (msgs_buf.len > 0) buf_push(out, msgs_buf.data, msgs_buf.len);
    buf_printf(out, "],\"max_tokens\":%zu,\"stream\":true", max_tok ? max_tok : 16384);
    if (sys_buf.len > 0) buf_kv_str(out, true, "system", sys_buf.data);
    write_anth_tools(out, a, tools_json); buf_push_c(out, '}');
    buf_free(&sys_buf); buf_free(&msgs_buf);
}

/* ---------- Error Classifier & Stream Driver ---------- */

static bool body_is_context_exceeded(const char *body) {
    static const char *const needles[] = {
        "context length", "context_length", "maximum context", "max_context",
        "too many tokens", "prompt is too long", "exceeds", "kv cache"
    };
    for (size_t i = 0; i < sizeof(needles) / sizeof(needles[0]); i++) if (strcasestr(body, needles[i])) return true;
    return false;
}

static void classify_http_error(int status, const Buf *err_body, ChatResponse *out) {
    const char *body = (err_body && err_body->data) ? err_body->data : "";
    if (status == 402) out->err_code = LLM_PAYMENT_REQUIRED;
    else if (status == 401 || status == 403) out->err_code = LLM_AUTH_FAILED;
    else if (status == 429) out->err_code = (strcasestr(body, "daily") || strcasestr(body, "free-models-per-day")) ? LLM_DAILY_FREE_LIMIT : LLM_RATE_LIMITED;
    else if ((status == 400 || status == 413 || status == 422) && body_is_context_exceeded(body)) out->err_code = LLM_CONTEXT_EXCEEDED;
    else if (status == 404) out->err_code = LLM_MODEL_NOT_FOUND;
    else out->err_code = (status >= 500) ? LLM_PROVIDER_ERROR : LLM_MODEL_ERROR;
    snprintf(out->err_msg, sizeof(out->err_msg), "HTTP %d: %.300s", status, body);
}

int llm_stream_chat(const BsConfig *cfg, const char *provider, const char *model, const char *base_url,
                    const char *api_key, const char *api_kind, const char *pin_fp, const char *system_prompt,
                    char *const *history_json, size_t n_history, const char *tools_json_array,
                    const char *effort, const char *variant, volatile sig_atomic_t *cancel_flag,
                    llm_delta_cb delta_cb, void *delta_ctx, ChatResponse *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out)); buf_init(&out->text); buf_init(&out->thinking);
    bool is_anth = api_kind && !strcmp(api_kind, "anthropic-messages");
    char base[512], endpoint[600], wire_mod[256], auth_val[512];
    if (base_url && base_url[0]) snprintf(base, sizeof(base), "%s", base_url);
    else if (cfg && provider) base_url_for_provider(cfg, provider, base, sizeof(base));
    else snprintf(base, sizeof(base), "%s", BS_OPENROUTER_BASE);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';
    const char *suf = is_anth
        ? ((blen >= 9 && !strcmp(base + blen - 9, "/messages")) ? "" : (blen >= 3 && !strcmp(base + blen - 3, "/v1")) ? "/messages" : "/v1/messages")
        : ((blen >= 17 && !strcmp(base + blen - 17, "/chat/completions")) ? "" : "/chat/completions");
    snprintf(endpoint, sizeof(endpoint), "%s%s", base, suf);
    if (!cfg || !resolve_local_wire_model(cfg, provider ? provider : "", model ? model : "", wire_mod, sizeof(wire_mod)))
        wire_model_id(provider ? provider : "", model ? model : "", variant ? variant : "", wire_mod, sizeof(wire_mod));
    if (!wire_mod[0] && model) snprintf(wire_mod, sizeof(wire_mod), "%s", model);
    bool is_priv = is_private_peer_url(base);
    size_t max_tok = (cfg && provider && model) ? max_tokens_for(cfg, provider, model) : 16384;

    SseCtx sctx = { .is_anthropic = is_anth, .start_mono_ms = llm_mono_ms(), .delta_cb = delta_cb, .delta_ctx = delta_ctx, .out = out };
    arena_init(&sctx.arena, 8192);
    Buf req_body, err_body; buf_init(&req_body); buf_init(&err_body); buf_init(&sctx.text_tail); buf_init(&sctx.think_tail);
    if (is_anth) build_anthropic_request(&req_body, &sctx.arena, wire_mod, system_prompt, history_json, n_history, tools_json_array, max_tok);
    else build_openai_request(&req_body, wire_mod, system_prompt, history_json, n_history, tools_json_array, effort, max_tok, is_priv);

    const ProviderConfig *pc = (cfg && provider) ? config_find_provider(cfg, provider) : NULL;
    HttpHeader *hdrs = (HttpHeader *)calloc(5 + (pc ? pc->n_headers : 0), sizeof(HttpHeader));
    if (!hdrs) abort();
    size_t nh = 0;
    hdrs[nh++] = (HttpHeader){ "Content-Type", "application/json" };
    hdrs[nh++] = (HttpHeader){ "Accept", "text/event-stream" };
    if (is_anth) {
        if (api_key && api_key[0]) hdrs[nh++] = (HttpHeader){ "x-api-key", api_key };
        hdrs[nh++] = (HttpHeader){ "anthropic-version", "2023-06-01" };
    } else if (api_key && api_key[0]) {
        snprintf(auth_val, sizeof(auth_val), "Bearer %s", api_key); hdrs[nh++] = (HttpHeader){ "Authorization", auth_val };
    } else if (is_priv) hdrs[nh++] = (HttpHeader){ "Authorization", "Bearer local" };
    if (pc) for (size_t i = 0; i < pc->n_headers; i++) hdrs[nh++] = pc->headers[i];

    int status = 0;
    int rc = http_stream_sse("POST", endpoint, hdrs, nh, req_body.data, req_body.len, pin_fp, 120000, cancel_flag, &status, &err_body, llm_sse_event_cb, &sctx);
    free(hdrs); buf_free(&req_body); arena_free(&sctx.arena); buf_free(&sctx.text_tail); buf_free(&sctx.think_tail); free(sctx.amap);
    for (size_t i = 0; i < sctx.n_oa; i++) {
        ToolCall *tc = &out->tool_calls[i];
        if (sctx.oa[i].name.len > 0) { free(tc->name); tc->name = buf_take(&sctx.oa[i].name, NULL); } else buf_free(&sctx.oa[i].name);
        if (sctx.oa[i].args.len > 0) { free(tc->arguments); tc->arguments = buf_take(&sctx.oa[i].args, NULL); } else buf_free(&sctx.oa[i].args);
    }
    free(sctx.oa);

    int ret = 0;
    if (rc != 0) {
        out->err_code = (cancel_flag && *cancel_flag) ? LLM_INTERRUPTED : LLM_PROVIDER_ERROR;
        if (cancel_flag && *cancel_flag) snprintf(out->err_msg, sizeof(out->err_msg), "interrupted");
        else snprintf(out->err_msg, sizeof(out->err_msg), "connection/stream error to %.450s", endpoint);
        ret = -1;
    } else if (status < 200 || status >= 300) { classify_http_error(status, &err_body, out); ret = -1; }
    else if (!out->finish_reason[0]) snprintf(out->finish_reason, sizeof(out->finish_reason), "%s", out->loop_broken ? "length" : (out->n_tool_calls > 0 ? "tool_calls" : "stop"));
    buf_free(&err_body);
    return ret;
}
