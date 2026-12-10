#include "llm_int.h"
#include <arpa/inet.h>

/* ---------- URL & Error Helpers ---------- */

static bool ends_with_ci(const char *s, size_t len, const char *suf) {
    size_t slen = strlen(suf);
    return len >= slen && strncasecmp(s + len - slen, suf, slen) == 0;
}

static bool extract_http_host(const char *url, char *out, size_t cap) {
    if (!url || !cap) return false;
    const char *p = strncasecmp(url, "http://", 7) == 0 ? url + 7
                  : strncasecmp(url, "https://", 8) == 0 ? url + 8 : NULL;
    if (!p) return false;
    const char *end = p;
    while (*end && *end != '/' && *end != '?' && *end != '#') end++;
    const char *at = memchr(p, '@', (size_t)(end - p));
    if (at) p = at + 1;
    const char *hs = p, *he = end;
    if (p < end && *p == '[') {
        hs = p + 1;
        he = memchr(hs, ']', (size_t)(end - hs));
        if (!he) return false;
    } else if (p < end) {
        const char *col = memchr(p, ':', (size_t)(end - p));
        if (col) he = col;
    }
    size_t n = (size_t)(he - hs);
    if (n == 0 || n >= cap) return false;
    for (size_t i = 0; i < n; i++) out[i] = (char)tolower((unsigned char)hs[i]);
    out[n] = '\0';
    return true;
}

bool is_loopback_url(const char *url) {
    char h[256];
    if (!extract_http_host(url, h, sizeof(h))) return false;
    return strcmp(h, "127.0.0.1") == 0 || strcmp(h, "localhost") == 0 ||
           strcmp(h, "::1") == 0 || strcmp(h, "0:0:0:0:0:0:0:1") == 0 ||
           ends_with_ci(h, strlen(h), ".localhost");
}

bool is_private_peer_url(const char *url) {
    if (is_loopback_url(url)) return true;
    char h[256];
    if (!extract_http_host(url, h, sizeof(h))) return false;
    size_t len = strlen(h);
    if (ends_with_ci(h, len, ".local") || ends_with_ci(h, len, ".home") ||
        ends_with_ci(h, len, ".ts.net")) return true;
    struct in_addr addr;
    if (inet_pton(AF_INET, h, &addr) != 1) return false;
    const uint8_t *o = (const uint8_t *)&addr.s_addr;
    return o[0] == 10 || (o[0] == 172 && o[1] >= 16 && o[1] <= 31) ||
           (o[0] == 192 && o[1] == 168) || (o[0] == 100 && o[1] >= 64 && o[1] <= 127) || o[0] == 127;
}

const char *llm_error_code_str(LlmErrorCode c) {
    switch (c) {
    case LLM_OK: return "OK";
    case LLM_PAYMENT_REQUIRED: return "PAYMENT_REQUIRED";
    case LLM_RATE_LIMITED: return "RATE_LIMITED";
    case LLM_DAILY_FREE_LIMIT: return "DAILY_FREE_LIMIT";
    case LLM_AUTH_FAILED: return "AUTH_FAILED";
    case LLM_MODEL_NOT_FOUND: return "MODEL_NOT_FOUND";
    case LLM_PROVIDER_ERROR: return "PROVIDER_ERROR";
    case LLM_MODEL_ERROR: return "MODEL_ERROR";
    case LLM_ALL_MODELS_FAILED: return "ALL_MODELS_FAILED";
    case LLM_MAX_STEPS: return "MAX_STEPS";
    case LLM_REPEATED_TOOL_CALL: return "REPEATED_TOOL_CALL";
    case LLM_INTERRUPTED: return "INTERRUPTED";
    case LLM_NO_IMAGE_INPUT: return "NO_IMAGE_INPUT";
    case LLM_CONTEXT_EXCEEDED: return "context window exceeded";
    default: return "MODEL_ERROR";
    }
}

void chat_response_free(ChatResponse *r) {
    if (!r) return;
    buf_free(&r->text);
    buf_free(&r->thinking);
    for (size_t i = 0; i < r->n_tool_calls; i++) {
        free(r->tool_calls[i].id); free(r->tool_calls[i].name); free(r->tool_calls[i].arguments);
    }
    free(r->tool_calls);
    memset(r, 0, sizeof(*r));
}

/* ---------- Zero-Clone Request Builders ---------- */

void llm_arena_reset(Arena *a) {
    if (!a || !a->head) return;
    for (ArenaBlock *blk = a->head->next, *nxt; blk; blk = nxt) { nxt = blk->next; free(blk); }
    a->head->next = NULL;
    a->head->used = 0;
}

static void buf_kv_str(Buf *b, bool comma, const char *k, const char *v) {
    if (comma) buf_push_c(b, ',');
    buf_push_c(b, '"');
    if (k) json_escape_append(b, k, strlen(k));
    buf_puts(b, "\":\"");
    if (v) json_escape_append(b, v, strlen(v));
    buf_push_c(b, '"');
}

static bool is_nonempty_json_array(const char *s) {
    if (!s) return false;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s++ != '[') return false;
    while (*s && isspace((unsigned char)*s)) s++;
    return *s != ']' && *s != '\0';
}

static void build_openai_request(Buf *out, const char *wire_model, const char *system_prompt,
                                 char *const *history_json, size_t n_history,
                                 const char *tools_json, const char *effort, size_t max_tok, bool is_priv) {
    buf_push_c(out, '{'); buf_kv_str(out, false, "model", wire_model); buf_puts(out, ",\"messages\":[");
    bool has_msg = false;
    if (system_prompt && system_prompt[0]) {
        buf_puts(out, "{\"role\":\"system\""); buf_kv_str(out, true, "content", system_prompt); buf_push_c(out, '}');
        has_msg = true;
    }
    for (size_t i = 0; i < n_history; i++) {
        if (!history_json[i] || !history_json[i][0]) continue;
        if (has_msg) buf_push_c(out, ',');
        buf_puts(out, history_json[i]);
        has_msg = true;
    }
    buf_puts(out, "],\"stream\":true,\"stream_options\":{\"include_usage\":true}");
    if (is_nonempty_json_array(tools_json)) buf_printf(out, ",\"tools\":%s,\"tool_choice\":\"auto\"", tools_json);
    if (!is_priv && max_tok > 0) buf_printf(out, ",\"max_tokens\":%zu", max_tok);
    if (effort && effort[0]) buf_kv_str(out, true, "reasoning_effort", strcmp(effort, "off") == 0 ? "none" : effort);
    buf_push_c(out, '}');
}

static void write_anth_tools(Buf *out, Arena *a, const char *tools_json) {
    if (!is_nonempty_json_array(tools_json)) return;
    llm_arena_reset(a);
    Json *tarr = json_parse(a, tools_json, strlen(tools_json), NULL, 0);
    if (!tarr || tarr->kind != J_ARR || tarr->u.arr.len == 0) return;
    buf_puts(out, ",\"tools\":[");
    for (size_t i = 0, n = 0; i < tarr->u.arr.len; i++) {
        Json *fn = json_get(tarr->u.arr.items[i], "function");
        const char *tname = fn ? json_str(fn, "name", NULL) : NULL;
        if (!tname || !tname[0]) continue;
        if (n++) buf_push_c(out, ',');
        buf_push_c(out, '{');
        buf_kv_str(out, false, "name", tname);
        buf_kv_str(out, true, "description", json_str(fn, "description", ""));
        buf_puts(out, ",\"input_schema\":");
        Json *params = json_get(fn, "parameters");
        if (params && params->kind == J_OBJ) json_write(out, params); else buf_puts(out, "{\"type\":\"object\"}");
        buf_push_c(out, '}');
    }
    buf_push_c(out, ']');
}

static void write_anth_user_parts(Buf *msgs_buf, const Json *carr) {
    buf_puts(msgs_buf, "{\"role\":\"user\",\"content\":[");
    bool ufirst = true;
    for (size_t j = 0; j < carr->u.arr.len; j++) {
        Json *pt = carr->u.arr.items[j];
        const char *pt_type = json_str(pt, "type", "");
        if (!strcmp(pt_type, "text")) {
            if (!ufirst) buf_push_c(msgs_buf, ',');
            ufirst = false;
            buf_puts(msgs_buf, "{\"type\":\"text\"");
            buf_kv_str(msgs_buf, true, "text", json_str(pt, "text", ""));
            buf_push_c(msgs_buf, '}');
        } else if (!strcmp(pt_type, "image_url")) {
            const char *u = json_str(json_get(pt, "image_url"), "url", NULL);
            const char *b64m = u && !strncmp(u, "data:", 5) ? strstr(u + 5, ";base64,") : NULL;
            if (b64m) {
                if (!ufirst) buf_push_c(msgs_buf, ',');
                ufirst = false;
                char mt[64];
                size_t ml = (size_t)(b64m - (u + 5));
                if (ml >= sizeof(mt)) ml = sizeof(mt) - 1;
                memcpy(mt, u + 5, ml); mt[ml] = '\0';
                buf_puts(msgs_buf, "{\"type\":\"image\",\"source\":{\"type\":\"base64\"");
                buf_kv_str(msgs_buf, true, "media_type", mt);
                buf_kv_str(msgs_buf, true, "data", b64m + 8);
                buf_puts(msgs_buf, "}}");
            }
        } else if (!strcmp(pt_type, "file")) {
            const char *fd = json_str(json_get(pt, "file"), "file_data", NULL);
            const char *b64m = fd && !strncmp(fd, "data:application/pdf;base64,", 28) ? fd + 28 : NULL;
            if (b64m) {
                if (!ufirst) buf_push_c(msgs_buf, ',');
                ufirst = false;
                buf_puts(msgs_buf, "{\"type\":\"document\",\"source\":{\"type\":\"base64\"");
                buf_kv_str(msgs_buf, true, "media_type", "application/pdf");
                buf_kv_str(msgs_buf, true, "data", b64m);
                buf_puts(msgs_buf, "}}");
            }
        }
    }
    buf_puts(msgs_buf, "]}");
}

static void build_anthropic_request(Buf *out, Arena *a, const char *wire_model,
                                    const char *system_prompt, char *const *history_json,
                                    size_t n_history, const char *tools_json, size_t max_tok) {
    Buf sys_buf, msgs_buf;
    buf_init(&sys_buf); buf_init(&msgs_buf);
    if (system_prompt && system_prompt[0]) buf_puts(&sys_buf, system_prompt);

    bool has_msg = false, in_tg = false, has_tr = false;
    for (size_t i = 0; i < n_history; i++) {
        if (!history_json[i] || !history_json[i][0]) continue;
        llm_arena_reset(a);
        Json *m = json_parse(a, history_json[i], strlen(history_json[i]), NULL, 0);
        if (!m || m->kind != J_OBJ) continue;
        const char *role = json_str(m, "role", "user");
        if (strcmp(role, "system") == 0) {
            const char *sc = json_str(m, "content", NULL);
            if (sc && sc[0]) { if (sys_buf.len) buf_puts(&sys_buf, "\n\n"); buf_puts(&sys_buf, sc); }
            continue;
        }
        if (strcmp(role, "tool") == 0) {
            if (!in_tg) {
                if (has_msg) buf_push_c(&msgs_buf, ',');
                buf_puts(&msgs_buf, "{\"role\":\"user\",\"content\":[");
                in_tg = true; has_tr = false;
            }
            if (has_tr) buf_push_c(&msgs_buf, ',');
            buf_puts(&msgs_buf, "{\"type\":\"tool_result\"");
            buf_kv_str(&msgs_buf, true, "tool_use_id", json_str(m, "tool_call_id", "call_0"));
            buf_kv_str(&msgs_buf, true, "content", json_str(m, "content", ""));
            buf_push_c(&msgs_buf, '}');
            has_tr = has_msg = true;
            continue;
        }
        if (in_tg) { buf_puts(&msgs_buf, "]}"); in_tg = false; }
        if (has_msg) buf_push_c(&msgs_buf, ',');
        has_msg = true;

        Json *tcs = json_get(m, "tool_calls");
        if (strcmp(role, "assistant") == 0 && tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0) {
            buf_puts(&msgs_buf, "{\"role\":\"assistant\",\"content\":[");
            bool first = true;
            const char *txt = json_str(m, "content", NULL);
            if (txt && txt[0]) {
                buf_puts(&msgs_buf, "{\"type\":\"text\"");
                buf_kv_str(&msgs_buf, true, "text", txt);
                buf_push_c(&msgs_buf, '}');
                first = false;
            }
            for (size_t j = 0; j < tcs->u.arr.len; j++) {
                Json *tc = tcs->u.arr.items[j];
                if (!tc || tc->kind != J_OBJ) continue;
                if (!first) buf_push_c(&msgs_buf, ',');
                first = false;
                Json *fn = json_get(tc, "function");
                const char *ta = fn ? json_str(fn, "arguments", "{}") : json_str(tc, "arguments", "{}");
                Json *pa = (ta && ta[0]) ? json_parse(a, ta, strlen(ta), NULL, 0) : NULL;
                buf_puts(&msgs_buf, "{\"type\":\"tool_use\"");
                buf_kv_str(&msgs_buf, true, "id", json_str(tc, "id", "call_0"));
                buf_kv_str(&msgs_buf, true, "name", fn ? json_str(fn, "name", "") : json_str(tc, "name", ""));
                buf_puts(&msgs_buf, ",\"input\":");
                if (pa && pa->kind == J_OBJ) json_write(&msgs_buf, pa); else buf_puts(&msgs_buf, "{}");
                buf_push_c(&msgs_buf, '}');
            }
            buf_puts(&msgs_buf, "]}");
        } else if (strcmp(role, "user") == 0) {
            Json *carr = json_get(m, "content");
            if (carr && carr->kind == J_ARR) write_anth_user_parts(&msgs_buf, carr);
            else buf_puts(&msgs_buf, history_json[i]);
        } else buf_puts(&msgs_buf, history_json[i]);
    }
    if (in_tg) buf_puts(&msgs_buf, "]}");

    buf_push_c(out, '{');
    buf_kv_str(out, false, "model", wire_model);
    buf_puts(out, ",\"messages\":[");
    if (msgs_buf.len > 0) buf_push(out, msgs_buf.data, msgs_buf.len);
    buf_printf(out, "],\"max_tokens\":%zu,\"stream\":true", max_tok ? max_tok : 16384);
    if (sys_buf.len > 0) buf_kv_str(out, true, "system", sys_buf.data);
    write_anth_tools(out, a, tools_json);
    buf_push_c(out, '}');
    buf_free(&sys_buf); buf_free(&msgs_buf);
}

/* ---------- Error Classifier & Stream Driver ---------- */

static bool body_is_context_exceeded(const char *body) {
    static const char *const needles[] = {
        "context length", "context_length", "maximum context", "max_context",
        "too many tokens", "prompt is too long", "exceeds", "kv cache"
    };
    for (size_t i = 0; i < sizeof(needles) / sizeof(needles[0]); i++) {
        if (strcasestr(body, needles[i])) return true;
    }
    return false;
}

static void classify_http_error(int status, const Buf *err_body, ChatResponse *out) {
    const char *body = (err_body && err_body->data) ? err_body->data : "";
    if (status == 402) out->err_code = LLM_PAYMENT_REQUIRED;
    else if (status == 401 || status == 403) out->err_code = LLM_AUTH_FAILED;
    else if (status == 429) {
        bool daily = strcasestr(body, "daily") || strcasestr(body, "free-models-per-day");
        out->err_code = daily ? LLM_DAILY_FREE_LIMIT : LLM_RATE_LIMITED;
    } else if ((status == 400 || status == 413 || status == 422) && body_is_context_exceeded(body)) {
        out->err_code = LLM_CONTEXT_EXCEEDED;
    } else if (status == 404) out->err_code = LLM_MODEL_NOT_FOUND;
    else out->err_code = (status >= 500) ? LLM_PROVIDER_ERROR : LLM_MODEL_ERROR;
    snprintf(out->err_msg, sizeof(out->err_msg), "HTTP %d: %.300s", status, body);
}

int llm_stream_chat(const BsConfig *cfg, const char *provider, const char *model,
                    const char *base_url, const char *api_key, const char *api_kind,
                    const char *pin_fp, const char *system_prompt,
                    char *const *history_json, size_t n_history,
                    const char *tools_json_array, const char *effort, const char *variant,
                    volatile sig_atomic_t *cancel_flag,
                    llm_delta_cb delta_cb, void *delta_ctx, ChatResponse *out) {
    if (!out) return -1;
    memset(out, 0, sizeof(*out));
    buf_init(&out->text); buf_init(&out->thinking);

    bool is_anth = api_kind && strcmp(api_kind, "anthropic-messages") == 0;
    char base[512], endpoint[600], wire_mod[256], auth_val[512];
    if (base_url && base_url[0]) snprintf(base, sizeof(base), "%s", base_url);
    else if (cfg && provider) base_url_for_provider(cfg, provider, base, sizeof(base));
    else snprintf(base, sizeof(base), "%s", BS_OPENROUTER_BASE);
    size_t blen = strlen(base);
    while (blen > 0 && base[blen - 1] == '/') base[--blen] = '\0';

    const char *suf = is_anth
        ? ((blen >= 9 && strcmp(base + blen - 9, "/messages") == 0) ? ""
           : (blen >= 3 && strcmp(base + blen - 3, "/v1") == 0) ? "/messages" : "/v1/messages")
        : ((blen >= 17 && strcmp(base + blen - 17, "/chat/completions") == 0) ? "" : "/chat/completions");
    snprintf(endpoint, sizeof(endpoint), "%s%s", base, suf);

    if (!cfg || !resolve_local_wire_model(cfg, provider ? provider : "", model ? model : "", wire_mod, sizeof(wire_mod)))
        wire_model_id(provider ? provider : "", model ? model : "", variant ? variant : "", wire_mod, sizeof(wire_mod));
    if (!wire_mod[0] && model) snprintf(wire_mod, sizeof(wire_mod), "%s", model);
    bool is_priv = is_private_peer_url(base);
    size_t max_tok = (cfg && provider && model) ? max_tokens_for(cfg, provider, model) : 16384;

    SseCtx sctx = { .is_anthropic = is_anth, .start_mono_ms = llm_mono_ms(),
                    .delta_cb = delta_cb, .delta_ctx = delta_ctx, .out = out };
    arena_init(&sctx.arena, 8192);
    Buf req_body, err_body;
    buf_init(&req_body); buf_init(&err_body);
    buf_init(&sctx.text_tail); buf_init(&sctx.think_tail);
    if (is_anth) build_anthropic_request(&req_body, &sctx.arena, wire_mod, system_prompt,
                                         history_json, n_history, tools_json_array, max_tok);
    else build_openai_request(&req_body, wire_mod, system_prompt, history_json,
                              n_history, tools_json_array, effort, max_tok, is_priv);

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
        snprintf(auth_val, sizeof(auth_val), "Bearer %s", api_key);
        hdrs[nh++] = (HttpHeader){ "Authorization", auth_val };
    } else if (is_priv) hdrs[nh++] = (HttpHeader){ "Authorization", "Bearer local" };
    if (pc) for (size_t i = 0; i < pc->n_headers; i++) hdrs[nh++] = pc->headers[i];

    int status = 0;
    int rc = http_stream_sse("POST", endpoint, hdrs, nh, req_body.data, req_body.len,
                             pin_fp, 120000, cancel_flag, &status, &err_body, llm_sse_event_cb, &sctx);
    free(hdrs); buf_free(&req_body); arena_free(&sctx.arena);
    buf_free(&sctx.text_tail); buf_free(&sctx.think_tail);

    for (size_t i = 0; i < sctx.n_amap; i++) {
        ToolCall *tc = &out->tool_calls[sctx.amap[i].tc_idx];
        free(tc->arguments);
        tc->arguments = buf_take(&sctx.amap[i].args, NULL);
    }
    free(sctx.amap);

    int ret = 0;
    if (rc != 0) {
        out->err_code = (cancel_flag && *cancel_flag) ? LLM_INTERRUPTED : LLM_PROVIDER_ERROR;
        if (cancel_flag && *cancel_flag) snprintf(out->err_msg, sizeof(out->err_msg), "interrupted");
        else snprintf(out->err_msg, sizeof(out->err_msg), "connection/stream error to %.450s", endpoint);
        ret = -1;
    } else if (status < 200 || status >= 300) {
        classify_http_error(status, &err_body, out);
        ret = -1;
    } else if (!out->finish_reason[0]) {
        snprintf(out->finish_reason, sizeof(out->finish_reason), "%s",
                 out->loop_broken ? "length" : (out->n_tool_calls > 0 ? "tool_calls" : "stop"));
    }
    buf_free(&err_body);
    return ret;
}
