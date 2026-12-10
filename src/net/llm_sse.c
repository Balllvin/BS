#include "llm_int.h"

double llm_mono_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static bool has_repetition_loop(const char *b, size_t n) {
    for (size_t p = 24; p <= 120 && p * 4 <= n; p++) {
        if (memcmp(b + n - p, b + n - 2 * p, p) == 0 &&
            memcmp(b + n - 2 * p, b + n - 3 * p, p) == 0) return true;
    }
    return false;
}

static void emit_piece(SseCtx *c, bool is_think, const char *s, size_t len) {
    if (!s || len == 0) return;
    buf_push(is_think ? &c->out->thinking : &c->out->text, s, len);
    double now = llm_mono_ms();
    if (c->first_tok_mono_ms <= 0.0) {
        c->first_tok_mono_ms = now;
        if (!c->has_server_ttft) {
            c->out->stats.ttft_ms = now - c->start_mono_ms;
            c->out->stats.has_stats = true;
        }
    }
    c->tokens_seen++;
    double elapsed_s = (now - c->first_tok_mono_ms) / 1000.0;
    if (!c->has_server_tps && elapsed_s > 0.05 && c->tokens_seen > 1) {
        c->out->stats.decode_tok_s = round(((double)(c->tokens_seen - 1) / elapsed_s) * 10.0) / 10.0;
        c->out->stats.has_stats = true;
    }
    Buf *tail = is_think ? &c->think_tail : &c->text_tail;
    buf_push(tail, s, len);
    if (tail->len > 2400) {
        size_t cut = tail->len - 1600;
        while (cut < tail->len && ((unsigned char)tail->data[cut] & 0xC0) == 0x80) cut++;
        memmove(tail->data, tail->data + cut, tail->len - cut);
        tail->len -= cut;
        tail->data[tail->len] = '\0';
    }
    if (tail->len >= 240 && has_repetition_loop(tail->data, tail->len)) c->out->loop_broken = true;
    if (c->delta_cb) c->delta_cb(is_think ? "thinking" : "delta", s, NULL, c->delta_ctx);
}

static void append_str_field(char **dst, const char *add) {
    if (!add || !add[0]) return;
    size_t old_len = *dst ? strlen(*dst) : 0, add_len = strlen(add);
    char *p = (char *)realloc(*dst, old_len + add_len + 1);
    if (!p) abort();
    memcpy(p + old_len, add, add_len + 1);
    *dst = p;
}

static ToolCall *ensure_tool_call(ChatResponse *r, size_t idx) {
    if (idx < r->n_tool_calls) return &r->tool_calls[idx];
    size_t new_n = idx + 1;
    ToolCall *tc = (ToolCall *)realloc(r->tool_calls, new_n * sizeof(ToolCall));
    if (!tc) abort();
    for (size_t i = r->n_tool_calls; i < new_n; i++) {
        char def_id[32];
        snprintf(def_id, sizeof(def_id), "call_%zu", i);
        tc[i] = (ToolCall){ bs_strdup(def_id), bs_strdup(""), bs_strdup("") };
    }
    r->tool_calls = tc;
    r->n_tool_calls = new_n;
    return &r->tool_calls[idx];
}

static AnthMap *find_amap(SseCtx *c, int block_idx, bool create) {
    for (size_t i = 0; i < c->n_amap; i++) {
        if (c->amap[i].block_idx == block_idx) return &c->amap[i];
    }
    if (!create) return NULL;
    if (c->n_amap == c->cap_amap) {
        c->cap_amap = c->cap_amap ? c->cap_amap * 2 : 8;
        c->amap = (AnthMap *)realloc(c->amap, c->cap_amap * sizeof(AnthMap));
        if (!c->amap) abort();
    }
    size_t tc_idx = c->out->n_tool_calls;
    (void)ensure_tool_call(c->out, tc_idx);
    AnthMap *m = &c->amap[c->n_amap++];
    m->block_idx = block_idx; m->tc_idx = tc_idx; buf_init(&m->args);
    return m;
}

static void handle_openai_json(SseCtx *c, const Json *v) {
    Json *choices = json_get(v, "choices");
    if (!choices || choices->kind != J_ARR) return;
    for (size_t i = 0; i < choices->u.arr.len; i++) {
        Json *ch = choices->u.arr.items[i];
        const char *fr = json_str(ch, "finish_reason", NULL);
        if (fr && fr[0]) snprintf(c->out->finish_reason, sizeof(c->out->finish_reason), "%s", fr);
        Json *delta = json_get(ch, "delta");
        if (!delta || delta->kind != J_OBJ) continue;
        static const char *const flds[3] = { "reasoning_content", "reasoning", "content" };
        for (int f = 0; f < 3; f++) {
            Json *sv = json_get(delta, flds[f]);
            if (sv && sv->kind == J_STR) emit_piece(c, f < 2, sv->u.str.s, sv->u.str.len);
        }
        Json *tcs = json_get(delta, "tool_calls");
        if (!tcs || tcs->kind != J_ARR) continue;
        for (size_t j = 0; j < tcs->u.arr.len; j++) {
            Json *tc = tcs->u.arr.items[j];
            int64_t idx = json_i64(tc, "index", 0);
            if (idx < 0 || idx > 4096) continue;
            ToolCall *slot = ensure_tool_call(c->out, (size_t)idx);
            const char *id = json_str(tc, "id", NULL);
            if (id && id[0]) { free(slot->id); slot->id = bs_strdup(id); }
            Json *fn = json_get(tc, "function");
            if (fn && fn->kind == J_OBJ) {
                append_str_field(&slot->name, json_str(fn, "name", NULL));
                append_str_field(&slot->arguments, json_str(fn, "arguments", NULL));
            }
        }
    }
}

static void handle_anthropic_json(SseCtx *c, const Json *v) {
    const char *kind = json_str(v, "type", "");
    int bidx = (int)json_i64(v, "index", 0);
    if (strcmp(kind, "content_block_start") == 0) {
        Json *cb = json_get(v, "content_block");
        if (cb && strcmp(json_str(cb, "type", ""), "tool_use") == 0) {
            AnthMap *am = find_amap(c, bidx, true);
            ToolCall *tc = &c->out->tool_calls[am->tc_idx];
            free(tc->id); free(tc->name);
            tc->id = bs_strdup(json_str(cb, "id", "call_0"));
            tc->name = bs_strdup(json_str(cb, "name", ""));
        }
    } else if (strcmp(kind, "content_block_delta") == 0) {
        Json *d = json_get(v, "delta");
        const char *dt = json_str(d, "type", "");
        if (strcmp(dt, "text_delta") == 0 || strcmp(dt, "thinking_delta") == 0) {
            bool is_th = (dt[1] == 'h');
            Json *t = json_get(d, is_th ? "thinking" : "text");
            if (t && t->kind == J_STR) emit_piece(c, is_th, t->u.str.s, t->u.str.len);
        } else if (strcmp(dt, "input_json_delta") == 0) {
            Json *pj = json_get(d, "partial_json");
            AnthMap *m = find_amap(c, bidx, false);
            if (m && pj && pj->kind == J_STR) buf_push(&m->args, pj->u.str.s, pj->u.str.len);
        }
    } else if (strcmp(kind, "message_delta") == 0) {
        const char *sr = json_str(json_get(v, "delta"), "stop_reason", NULL);
        if (sr && sr[0]) snprintf(c->out->finish_reason, sizeof(c->out->finish_reason), "%s",
                                  strcmp(sr, "tool_use") == 0 ? "tool_calls" : sr);
    }
}

static void set_u64_nz(const Json *o, const char *k1, const char *k2, uint64_t *dst, bool *flag) {
    if (!o || o->kind != J_OBJ) return;
    int64_t x = json_i64(o, k1, k2 ? json_i64(o, k2, -1) : -1);
    if (x >= 0) {
        if (flag) *flag = true;
        if (x > 0 || *dst == 0) *dst = (uint64_t)x;
    }
}

static void update_cached_max(const Json *o, const char *key, LiveStats *st) {
    if (!o || o->kind != J_OBJ) return;
    int64_t x = json_i64(o, key, -1);
    if (x >= 0) {
        st->has_stats = true;
        if ((uint64_t)x > st->cached_tokens) st->cached_tokens = (uint64_t)x;
    }
}

static void extract_stats(SseCtx *c, const Json *v) {
    LiveStats *st = &c->out->stats;
    Json *s = json_get(v, "stats");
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
    Json *u = json_get(v, "usage");
    if (!u) u = json_get(json_get(v, "message"), "usage");
    if (u && u->kind == J_OBJ) {
        set_u64_nz(u, "prompt_tokens", "input_tokens", &st->prompt_tokens, &st->has_stats);
        set_u64_nz(u, "completion_tokens", "output_tokens", &st->completion_tokens, &st->has_stats);
        update_cached_max(json_get(u, "prompt_tokens_details"), "cached_tokens", st);
        update_cached_max(u, "cached_tokens", st);
        update_cached_max(u, "cache_read_input_tokens", st);
    }
    Json *tm = json_get(v, "timings");
    if (tm && tm->kind == J_OBJ) {
        if (st->prompt_tokens == 0) set_u64_nz(tm, "prompt_n", NULL, &st->prompt_tokens, &st->has_stats);
        if (st->completion_tokens == 0) set_u64_nz(tm, "predicted_n", NULL, &st->completion_tokens, &st->has_stats);
        update_cached_max(tm, "cache_n", st);
        double pm = json_num(tm, "prompt_ms", -1.0), ps = json_num(tm, "predicted_per_second", -1.0);
        if (pm >= 0.0) { st->ttft_ms = pm; c->has_server_ttft = st->has_stats = true; }
        if (ps > 0.0) { st->decode_tok_s = round(ps * 10.0) / 10.0; c->has_server_tps = st->has_stats = true; }
    }
    Json *metrics = json_get(v, "metrics");
    update_cached_max(json_get(metrics, "cache"), "matched_tokens", st);
    update_cached_max(json_get(v, "cache"), "matched_tokens", st);
    if (st->prompt_tokens > 0) {
        double pct = round(((double)st->cached_tokens / (double)st->prompt_tokens) * 100.0);
        if (pct > 100.0) pct = 100.0;
        st->cache_hit_pct = pct;
    }
}

int llm_sse_event_cb(const char *event_name, const char *data, size_t len, void *ctx) {
    (void)event_name;
    SseCtx *c = (SseCtx *)ctx;
    while (len > 0 && isspace((unsigned char)*data)) { data++; len--; }
    while (len > 0 && isspace((unsigned char)data[len - 1])) len--;
    if (len == 0 || (len == 6 && memcmp(data, "[DONE]", 6) == 0)) return 0;

    llm_arena_reset(&c->arena);
    Json *v = json_parse(&c->arena, data, len, NULL, 0);
    if (!v || v->kind != J_OBJ) return 0;
    if (c->is_anthropic) handle_anthropic_json(c, v);
    else handle_openai_json(c, v);
    extract_stats(c, v);
    if (c->out->stats.has_stats && c->delta_cb) c->delta_cb("stats", NULL, &c->out->stats, c->delta_ctx);
    return c->out->loop_broken ? 1 : 0;
}
