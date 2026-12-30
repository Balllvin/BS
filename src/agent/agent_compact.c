#include "bs_agent.h"

#define RECOVER_MAX_TOOL_BYTES 16384U
#define COMPACT_KEEP_MIN 6U
#define COMPACT_MAX_FILES 48U
#define COMPACT_MAX_CMDS 12U
#define COMPACT_MAX_ERRS 8U
#define SCREENSHOT_ATTACH_TEXT "[screen screenshot attached]"
#define SCREENSHOT_MSG_PREFIX "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[screen screenshot attached]\""

static bool msg_is_role(const char *raw_json, const char *want) {
    if (!raw_json || !want) return false;
    size_t wl = strlen(want);
    if (!strncmp(raw_json, "{\"role\":\"", 9)) return !strncmp(raw_json + 9, want, wl) && raw_json[9 + wl] == '"';
    Arena a; arena_init(&a, 2048); Json *m = json_parse(&a, raw_json, strlen(raw_json), NULL, 0);
    bool ok = m && m->kind == J_OBJ && !strcmp(json_str(m, "role", ""), want); arena_free(&a); return ok;
}
static void recompute_history_bytes(AgentSession *s) {
    size_t tot = 0; for (size_t i = 0; i < s->n_history; i++) tot += s->history[i] ? strlen(s->history[i]) : 0;
    s->history_bytes = tot;
}
static void replace_history_entry(AgentSession *s, size_t idx, char *new_str, size_t new_len) {
    if (s->history[idx]) { size_t ol = strlen(s->history[idx]); s->history_bytes = (s->history_bytes >= ol) ? (s->history_bytes - ol) : 0; free(s->history[idx]); }
    s->history[idx] = new_str; s->history_bytes += new_len;
}
static void history_reserve(AgentSession *s) {
    if (s->n_history == s->cap_history) { s->cap_history = s->cap_history ? s->cap_history * 2 : 32; void *np = realloc(s->history, s->cap_history * sizeof(char *)); if (!np) abort(); s->history = (char **)np; }
}
void bs_agent_history_push_take(AgentSession *s, Buf *b) {
    if (!s || !b) return;
    history_reserve(s); size_t len = 0; s->history[s->n_history++] = buf_take(b, &len); s->history_bytes += len;
}
void bs_agent_history_push(AgentSession *s, const char *json_msg) {
    if (!s || !json_msg) return;
    history_reserve(s); size_t len = strlen(json_msg); char *copy = (char *)malloc(len + 1); if (!copy) abort();
    memcpy(copy, json_msg, len + 1); s->history[s->n_history++] = copy; s->history_bytes += len;
}
void bs_agent_history_clear(AgentSession *s) {
    if (!s) return;
    for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history); s->history = NULL; s->n_history = s->cap_history = s->history_bytes = s->sanitized_up_to = 0;
}
size_t bs_agent_estimate_history_tokens(const AgentSession *s) { return s ? (s->history_bytes / 4) : 0; }
size_t bs_agent_compact_trigger_tokens(const AgentSession *s, size_t cw) {
    if (!s || s->cfg.compact_threshold == 0 || cw == 0) return 0;
    size_t cap = (cw > 8192) ? (cw - 8192) : cw, min_hr = (cw >= 16384) ? BS_COMPACT_MIN_HEADROOM : (cw / 4);
    if (s->prompt_floor_tokens > cap || cap - s->prompt_floor_tokens < min_hr) return 0;
    size_t min_trig = s->prompt_floor_tokens + min_hr, t = s->cfg.compact_threshold;
    size_t trig = (t <= 100) ? ((cw * t) / 100) : t; if (trig > cap) trig = cap;
    return trig < min_trig ? min_trig : trig;
}
size_t bs_agent_current_tokens(const AgentSession *s) {
    if (!s) return 0;
    size_t est = s->prompt_floor_tokens + bs_agent_estimate_history_tokens(s);
    if (s->last_stats.prompt_tokens > 0) {
        uint64_t tot = s->last_stats.prompt_tokens + s->last_stats.completion_tokens;
        size_t act = (tot > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)tot; return act > est ? act : est;
    }
    return est;
}
void bs_agent_evict_turn_blobs(AgentSession *s, const char *prompt, char *user_msg_ptr,
                               size_t n_imgs, char **transient_imgs, size_t n_transient_imgs) {
    if (n_imgs > 0 && user_msg_ptr && prompt) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == user_msg_ptr && !strncmp(s->history[hi], "{\"role\":\"user\",\"content\":[", 26)) {
                Buf slim; buf_init(&slim); bs_agent_write_user_msg(&slim, prompt, strlen(prompt));
                size_t nlen = slim.len; replace_history_entry(s, hi, buf_take(&slim, NULL), nlen); break;
            }
        }
    }
    size_t pfx_len = strlen(SCREENSHOT_MSG_PREFIX);
    static const char k_shot[] = "{\"role\":\"user\",\"content\":\"" SCREENSHOT_ATTACH_TEXT "\"}";
    for (size_t ti = 0; ti < n_transient_imgs; ti++) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == transient_imgs[ti] && !strncmp(s->history[hi], SCREENSHOT_MSG_PREFIX, pfx_len)) {
                replace_history_entry(s, hi, bs_strdup(k_shot), sizeof(k_shot) - 1); break;
            }
        }
    }
    free(transient_imgs);
}

static void repair_dangling_asst(AgentSession *s, size_t *w) {
    if (*w == 0 || !s->history[*w - 1]) return;
    Arena ra; arena_init(&ra, 8192); Json *am = json_parse(&ra, s->history[*w - 1], strlen(s->history[*w - 1]), NULL, 0);
    Json *cv = (am && am->kind == J_OBJ) ? json_get(am, "content") : NULL;
    bool ht = (cv && cv->kind == J_STR && cv->u.str.s && !bs_str_is_blank(cv->u.str.s, cv->u.str.len)) || (cv && cv->kind == J_ARR && cv->u.arr.len > 0);
    free(s->history[*w - 1]);
    if (!ht) (*w)--;
    else { json_obj_del(am, "tool_calls"); Buf out; buf_init(&out); json_write(&out, am); s->history[*w - 1] = buf_take(&out, NULL); }
    arena_free(&ra);
}
static bool try_coalesce_plain_user(Arena *a, AgentSession *s, size_t w, const char *txt, size_t len) {
    if (w == 0 || !s->history[w - 1]) return false;
    Json *pm = json_parse(a, s->history[w - 1], strlen(s->history[w - 1]), NULL, 0);
    if (!pm || pm->kind != J_OBJ || strcmp(json_str(pm, "role", ""), "user") != 0) return false;
    Json *pcv = json_get(pm, "content"); if (!pcv || pcv->kind != J_STR || !pcv->u.str.s) return false;
    Buf mg, out; buf_init(&mg); buf_init(&out); buf_push(&mg, pcv->u.str.s, pcv->u.str.len);
    if (mg.len && len) buf_puts(&mg, "\n\n");
    if (len) buf_push(&mg, txt, len);
    bs_agent_write_user_msg(&out, mg.data, mg.len);
    buf_free(&mg); free(s->history[w - 1]); s->history[w - 1] = buf_take(&out, NULL); return true;
}
void bs_agent_sanitize_history(AgentSession *s, bool aggressive_trunc) {
    if (!s || s->n_history == 0) return;
    size_t start = aggressive_trunc ? 0 : s->sanitized_up_to;
    if (start > s->n_history) start = s->n_history;
    if (start > 0) start--;
    Arena a; arena_init(&a, 16384);
    bool have_tool_calls = false, pending_tool_asst = false;
    if (start > 0 && s->history[start - 1]) {
        Json *pm = json_parse(&a, s->history[start - 1], strlen(s->history[start - 1]), NULL, 0);
        const char *pr = (pm && pm->kind == J_OBJ) ? json_str(pm, "role", "") : "";
        if (!strcmp(pr, "tool")) have_tool_calls = true;
        else if (!strcmp(pr, "assistant")) {
            Json *tcs = json_get(pm, "tool_calls");
            have_tool_calls = pending_tool_asst = (tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0);
        }
    }
    static const char k_emp[] = "[harness sanitized empty entry]";
    static const char k_mal[] = "[harness sanitized malformed history entry]";
    size_t w = start;
    for (size_t i = start; i < s->n_history; i++) {
        char *raw = s->history[i];
        arena_reset(&a);
        size_t rlen = raw ? strlen(raw) : 0;
        Json *m = (raw && rlen) ? json_parse(&a, raw, rlen, NULL, 0) : NULL;
        if (!m || m->kind != J_OBJ) {
            if (pending_tool_asst) { repair_dangling_asst(s, &w); pending_tool_asst = false; }
            const char *fb = (raw && rlen) ? k_mal : k_emp;
            if (!try_coalesce_plain_user(&a, s, w, fb, strlen(fb))) {
                Buf out; buf_init(&out); buf_printf(&out, "{\"role\":\"user\",\"content\":\"%s\"}", fb);
                s->history[w++] = buf_take(&out, NULL);
            }
            free(raw); have_tool_calls = false; continue;
        }
        const char *role = json_str(m, "role", "user");
        bool needs_rewrite = !bs_is_valid_utf8(raw, rlen);
        if (pending_tool_asst && strcmp(role, "tool") != 0) { repair_dangling_asst(s, &w); pending_tool_asst = have_tool_calls = false; }
        if (!strcmp(role, "tool")) {
            pending_tool_asst = false;
            Json *cv = json_get(m, "content");
            if (aggressive_trunc && cv && cv->kind == J_STR && cv->u.str.len > RECOVER_MAX_TOOL_BYTES) {
                Buf tr; buf_init(&tr);
                buf_push(&tr, cv->u.str.s, bs_utf8_trunc_len(cv->u.str.s, RECOVER_MAX_TOOL_BYTES));
                buf_puts(&tr, "\n... [truncated during recovery]");
                json_obj_set(&a, m, "content", json_new_str(&a, tr.data)); buf_free(&tr); needs_rewrite = true;
            }
            if (!have_tool_calls) {
                const char *tcid = json_str(m, "tool_call_id", "call");
                const char *txt = (cv && cv->kind == J_STR && cv->u.str.s) ? cv->u.str.s : "";
                Buf umsg; buf_init(&umsg); buf_printf(&umsg, "[Previous tool output (%s)]\n%s", tcid, txt);
                if (!try_coalesce_plain_user(&a, s, w, umsg.data, umsg.len)) {
                    Buf out; buf_init(&out); bs_agent_write_user_msg(&out, umsg.data, umsg.len);
                    s->history[w++] = buf_take(&out, NULL);
                }
                buf_free(&umsg); free(raw); continue;
            }
        } else if (!strcmp(role, "assistant")) {
            Json *tcs = json_get(m, "tool_calls"), *cv = json_get(m, "content");
            bool has_tc = (tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0);
            if (!has_tc) {
                bool has_txt = (cv && cv->kind == J_STR && cv->u.str.s && !bs_str_is_blank(cv->u.str.s, cv->u.str.len)) ||
                               (cv && cv->kind == J_ARR && cv->u.arr.len > 0);
                if (!has_txt) { free(raw); have_tool_calls = false; continue; }
                if (tcs) { json_obj_del(m, "tool_calls"); needs_rewrite = true; }
            }
            have_tool_calls = pending_tool_asst = has_tc;
        } else if (!strcmp(role, "user")) {
            have_tool_calls = false;
            Json *cv = json_get(m, "content");
            if (cv && cv->kind == J_STR && cv->u.str.s && try_coalesce_plain_user(&a, s, w, cv->u.str.s, cv->u.str.len)) { free(raw); continue; }
        } else { have_tool_calls = false; }
        if (needs_rewrite) { Buf out; buf_init(&out); json_write(&out, m); free(raw); s->history[w++] = buf_take(&out, NULL); }
        else { s->history[w++] = raw; }
    }
    if (pending_tool_asst) repair_dangling_asst(s, &w);
    s->n_history = w; recompute_history_bytes(s); s->sanitized_up_to = s->n_history; arena_free(&a);
}

void bs_agent_push_recovery_msg(AgentSession *s, const char *err_summary) {
    if (!s) return;
    Buf body; buf_init(&body);
    const char *es = (err_summary && err_summary[0]) ? err_summary : "transient error";
    buf_printf(&body, "[Harness auto-recovery] The previous request/step hit an error: %.*s. "
               "History was automatically repaired/compacted so this thread continues without stopping. "
               "Diagnose or fix the underlying issue (including your own harness/tool call if needed) and continue fulfilling the user's request.",
               (int)bs_utf8_trunc_len(es, 260), es);
    bs_agent_push_user_msg(s, body.data, body.len); buf_free(&body);
}

bool bs_agent_sleep_interruptible(int ms, volatile sig_atomic_t *cancel_flag) {
    for (int rem = ms; rem > 0; ) { if (cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE)) return false; int sl = rem > 50 ? 50 : rem; poll(NULL, 0, sl); rem -= sl; }
    return !(cancel_flag && __atomic_load_n(cancel_flag, __ATOMIC_ACQUIRE));
}
static bool strip_media_from_history(AgentSession *s) {
    bool any = false; Arena a; arena_init(&a, 8192);
    static const char k_rm[] = "[attachment removed: model does not support this media type; continue using text/tools]";
    for (size_t i = 0; i < s->n_history; i++) {
        const char *raw = s->history[i]; if (!raw || (!strstr(raw, "\"image_url\"") && !strstr(raw, "\"file\""))) continue;
        arena_reset(&a);
        Json *m = json_parse(&a, raw, strlen(raw), NULL, 0), *cv = (m && m->kind == J_OBJ) ? json_get(m, "content") : NULL;
        if (!cv || cv->kind != J_ARR) continue;
        Json *na = json_new_arr(&a); bool chg = false;
        for (size_t k = 0; k < cv->u.arr.len; k++) {
            Json *it = cv->u.arr.items[k]; const char *tp = json_str(it, "type", "");
            if (!strcmp(tp, "image_url") || !strcmp(tp, "file")) { Json *rep = json_new_obj(&a); json_obj_set(&a, rep, "type", json_new_str(&a, "text")); json_obj_set(&a, rep, "text", json_new_str(&a, k_rm)); json_arr_push(&a, na, rep); chg = true; }
            else json_arr_push(&a, na, it);
        }
        if (chg) { json_obj_set(&a, m, "content", na); Buf out; buf_init(&out); json_write(&out, m); size_t nl = out.len; replace_history_entry(s, i, buf_take(&out, NULL), nl); any = true; }
    }
    arena_free(&a); if (any) s->sanitized_up_to = 0; return any;
}
static void trim_head_tail(const char *src, size_t slen, Buf *dst) {
    size_t keep = slen / 2; if (keep > 32768) keep = 32768; if (keep < 512) keep = 512;
    size_t head = bs_utf8_trunc_len(src, keep / 2), tw = keep / 2;
    size_t toff = (slen > tw) ? (slen - tw) : head;
    while (toff < slen && ((unsigned char)src[toff] & 0xC0U) == 0x80U) toff++;
    if (toff < head) toff = head;
    buf_push(dst, src, head); buf_puts(dst, "\n... [truncated to fit context window] ...\n");
    if (toff < slen) buf_push(dst, src + toff, slen - toff);
}
static bool shrink_largest_history_entry(AgentSession *s) {
    size_t best = 0, blen = 0;
    for (size_t i = 0; i < s->n_history; i++) { size_t l = s->history[i] ? strlen(s->history[i]) : 0; if (l > blen) { blen = l; best = i; } }
    if (blen <= 1024) return false;
    Arena a; arena_init(&a, 16384); bool shrunk = false;
    Json *m = json_parse(&a, s->history[best], blen, NULL, 0), *cv = (m && m->kind == J_OBJ) ? json_get(m, "content") : NULL;
    if (cv && cv->kind == J_STR && cv->u.str.s && cv->u.str.len > 1024) {
        Buf tr; buf_init(&tr); trim_head_tail(cv->u.str.s, cv->u.str.len, &tr);
        json_obj_set(&a, m, "content", json_new_strn(&a, tr.data, tr.len)); buf_free(&tr); shrunk = true;
    } else if (cv && cv->kind == J_ARR) {
        if (strip_media_from_history(s)) { arena_free(&a); return true; }
        Json *bt = NULL; size_t btl = 1024;
        for (size_t k = 0; k < cv->u.arr.len; k++) { Json *t = json_get(cv->u.arr.items[k], "text"); if (t && t->kind == J_STR && t->u.str.len > btl) { bt = cv->u.arr.items[k]; btl = t->u.str.len; } }
        if (bt) { Json *t = json_get(bt, "text"); Buf tr; buf_init(&tr); trim_head_tail(t->u.str.s, t->u.str.len, &tr); json_obj_set(&a, bt, "text", json_new_strn(&a, tr.data, tr.len)); buf_free(&tr); shrunk = true; }
    } else if (m && m->kind == J_OBJ) {
        Json *rc = json_get(m, "reasoning_content"); if (rc && rc->kind == J_STR && rc->u.str.len > 512) { json_obj_del(m, "reasoning_content"); shrunk = true; }
    }
    if (shrunk) { Buf out; buf_init(&out); json_write(&out, m); size_t nl = out.len; replace_history_entry(s, best, buf_take(&out, NULL), nl); s->sanitized_up_to = 0; }
    arena_free(&a); return shrunk;
}
bool bs_agent_recover_llm_error(AgentSession *s, LlmErrorCode *final_code, char *final_err,
                                size_t err_cap, int consec_errs, int retry_after_ms, bool *compacted_retry) {
    if (bs_agent_is_cancelled(s)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
    if (consec_errs > 8 || *final_code == LLM_AUTH_FAILED || *final_code == LLM_PAYMENT_REQUIRED ||
        *final_code == LLM_DAILY_FREE_LIMIT || *final_code == LLM_MODEL_NOT_FOUND || *final_code == LLM_INTERRUPTED || *final_code == LLM_COMPACTION_LIVELOCK) return false;
    char sm[192]; snprintf(sm, sizeof(sm), "auto-recovering (%d/8): %.*s", consec_errs, (int)bs_utf8_trunc_len(final_err, 120), final_err);
    bs_agent_emit_ev(s, "status", sm, NULL, NULL, true);
    if (*final_code == LLM_CONTEXT_EXCEEDED) {
        size_t before_b = s->history_bytes;
        if (!*compacted_retry) {
            *compacted_retry = true;
            if (s->n_history > COMPACT_KEEP_MIN) {
                int crc = bs_native_compact(s);
                if (crc == BS_COMPACT_LIVELOCK) { *final_code = LLM_COMPACTION_LIVELOCK; snprintf(final_err, err_cap, "%s", s->last_err); return false; }
                if (crc < 0 && bs_agent_is_cancelled(s)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
                bs_agent_sanitize_history(s, true); return true;
            }
            bs_agent_sanitize_history(s, true); return shrink_largest_history_entry(s) || s->history_bytes < before_b;
        }
        if (s->n_history > 4) {
            size_t drop = s->n_history / 2, ud = drop;
            while (ud < s->n_history && !msg_is_role(s->history[ud], "user")) ud++;
            if (ud < s->n_history) drop = ud;
            for (size_t k = 0; k < drop; k++) free(s->history[k]);
            memmove(s->history, s->history + drop, (s->n_history - drop) * sizeof(char *));
            s->n_history -= drop; recompute_history_bytes(s); s->sanitized_up_to = 0;
            bs_agent_sanitize_history(s, true); return true;
        }
        bs_agent_sanitize_history(s, true); return shrink_largest_history_entry(s) || s->history_bytes < before_b;
    }
    if (*final_code == LLM_INVALID_TOOL_ARGS) {
        if (consec_errs <= 3) {
            if (!bs_agent_sleep_interruptible(250 * consec_errs, s->tctx.cancel_flag)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
            return true;
        }
        s->sanitized_up_to = 0; bs_agent_sanitize_history(s, false);
        if (consec_errs == 4) { bs_agent_push_recovery_msg(s, "previous tool call had invalid JSON arguments; emit valid JSON arguments or answer directly."); bs_agent_sanitize_history(s, false); }
        if (bs_agent_is_cancelled(s)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
        return true;
    }
    if (*final_code == LLM_MODEL_ERROR || *final_code == LLM_NO_IMAGE_INPUT) {
        if (*final_code == LLM_NO_IMAGE_INPUT || consec_errs >= 2) (void)strip_media_from_history(s);
        s->sanitized_up_to = 0; bs_agent_sanitize_history(s, consec_errs >= 2);
        if (consec_errs == 1) { bs_agent_push_recovery_msg(s, final_err); bs_agent_sanitize_history(s, false); }
        if (bs_agent_is_cancelled(s)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
        return true;
    }
    bs_agent_sanitize_history(s, false);
    int sh = consec_errs < 1 ? 0 : (consec_errs > 5 ? 5 : consec_errs - 1);
    int backoff = 200 * (1 << sh);
    if (backoff > 4000) backoff = 4000;
    if (retry_after_ms > 0) { int ra = retry_after_ms > 60000 ? 60000 : retry_after_ms; if (ra > backoff) backoff = ra; }
    if (!bs_agent_sleep_interruptible(backoff, s->tctx.cancel_flag)) { *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted"); return false; }
    return true;
}

char *bs_agent_push_user_turn_msg(AgentSession *s, size_t turn_num, const char *prompt,
                                  const ImageAttachment *imgs, size_t n_imgs) {
    Buf user_msg; buf_init(&user_msg);
    if (n_imgs == 0) bs_agent_write_user_msg(&user_msg, prompt, strlen(prompt));
    else {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":"); bs_jstr(&user_msg, prompt); buf_push_c(&user_msg, '}');
        for (size_t i = 0; i < n_imgs; i++) {
            if (imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf")) {
                const char *bn = imgs[i].path ? strrchr(imgs[i].path, '/') : NULL;
                const char *fn = (bn && bn[1]) ? bn + 1 : (imgs[i].path && imgs[i].path[0] ? imgs[i].path : "document.pdf");
                buf_puts(&user_msg, ",{\"type\":\"file\",\"file\":{\"filename\":"); bs_jstr(&user_msg, fn);
                buf_printf(&user_msg, ",\"file_data\":\"data:application/pdf;base64,%s\"}}", imgs[i].b64);
            } else buf_printf(&user_msg, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:%s;base64,%s\"}}", imgs[i].mime, imgs[i].b64);
        }
        buf_puts(&user_msg, "]}");
    }
    bs_agent_history_push_take(s, &user_msg); char *ptr = s->history[s->n_history - 1];
    Buf ev_u; buf_init(&ev_u); buf_printf(&ev_u, "{\"turn\":%zu,\"source\":{\"kind\":\"user\"},\"content\":", turn_num);
    bs_jstr(&ev_u, prompt); buf_push_c(&ev_u, '}');
    bs_agent_append_session_str(s, "user/message", ev_u.data); buf_free(&ev_u);
    return ptr;
}

typedef struct {
    char *files[COMPACT_MAX_FILES]; uint8_t ops[COMPACT_MAX_FILES]; size_t n_files;
    char *cmds[COMPACT_MAX_CMDS]; size_t n_cmds;
    char *errs[COMPACT_MAX_ERRS]; size_t n_errs;
    Buf goal, prior, directives, todos;
} CompactDigest;

static void digest_add_file(CompactDigest *d, const char *p, uint8_t op) {
    if (!p || !*p) return;
    for (size_t i = 0; i < d->n_files; i++) if (!strcmp(d->files[i], p)) { d->ops[i] |= op; return; }
    if (d->n_files < COMPACT_MAX_FILES) { d->files[d->n_files] = bs_strdup(p); d->ops[d->n_files++] = op; }
}
static void digest_push_ring(char **arr, size_t *n, size_t cap, const char *s, size_t max_b) {
    if (!s || !*s) return;
    size_t len = bs_utf8_trunc_len(s, max_b), slen = strlen(s); char *copy = (char *)malloc(len + 4); if (!copy) abort();
    memcpy(copy, s, len); if (slen > len) memcpy(copy + len, "...", 4); else copy[len] = '\0';
    for (size_t i = 0; i < len; i++) if (copy[i] == '\n' || copy[i] == '\r') copy[i] = ' ';
    if (*n == cap) { free(arr[0]); memmove(arr, arr + 1, (cap - 1) * sizeof(char *)); (*n)--; }
    arr[(*n)++] = copy;
}
static void digest_scan_patch(CompactDigest *d, const char *patch) {
    static const char *const pfxs[] = { "*** Update File: ", "*** Add File: ", "*** Delete File: ", "*** Move to: " };
    for (const char *p = patch; p && *p; ) {
        const char *nl = strchr(p, '\n');
        size_t ll = nl ? (size_t)(nl - p) : strlen(p);
        for (size_t k = 0; k < 4; k++) {
            size_t pl = strlen(pfxs[k]);
            if (ll > pl && !memcmp(p, pfxs[k], pl)) {
                size_t fl = ll - pl;
                while (fl && (p[pl + fl - 1] == '\r' || p[pl + fl - 1] == ' ')) fl--;
                if (fl > 0 && fl < PATH_MAX) { char tmp[PATH_MAX]; memcpy(tmp, p + pl, fl); tmp[fl] = '\0'; digest_add_file(d, tmp, 8); }
            }
        }
        p = nl ? nl + 1 : NULL;
    }
}
static bool is_tool_err_text(const char *s, size_t len) {
    if (!s || !len) return false;
    if (!strncmp(s, "[exit ", 6) && atoi(s + 6) != 0) return true;
    return bs_fast_memmem_ci(s, len, "error:", 6) || bs_fast_memmem_ci(s, len, "failed", 6) ||
           bs_fast_memmem_ci(s, len, "rejected:", 9) || bs_fast_memmem_ci(s, len, "tool disabled:", 14) ||
           bs_fast_memmem_ci(s, len, "\"ok\":false", 10);
}
static void build_forensic_digest(const AgentSession *s, size_t cut, Buf *out) {
    CompactDigest d = {0};
    buf_init(&d.goal); buf_init(&d.prior); buf_init(&d.directives); buf_init(&d.todos);
    Arena a; arena_init(&a, 16384);
    Buf tmp; buf_init(&tmp);

    for (size_t i = 0; i < cut; i++) {
        const char *raw = s->history[i]; if (!raw || !*raw) continue;
        arena_reset(&a); Json *m = json_parse(&a, raw, strlen(raw), NULL, 0);
        if (!m || m->kind != J_OBJ) continue;
        const char *role = json_str(m, "role", "");
        if (!strcmp(role, "user")) {
            buf_clear(&tmp); bs_sess_text_of_json(json_get(m, "content"), &tmp);
            if (tmp.len > 0) {
                if (!strncmp(tmp.data, "[Compacted context]", 19) || !strncmp(tmp.data, "[Previous conversation summary]", 31)) {
                    if (!d.prior.len) buf_push(&d.prior, tmp.data, bs_utf8_trunc_len(tmp.data, 600));
                } else if (strncmp(tmp.data, "[Harness auto-recovery]", 23) &&
                           strncmp(tmp.data, "[screen screenshot attached]", 28) &&
                           strncmp(tmp.data, "[Previous tool output", 21) && strcmp(tmp.data, "Continue.")) {
                    if (!d.goal.len) { buf_push(&d.goal, tmp.data, bs_utf8_trunc_len(tmp.data, 500)); }
                    else if (d.directives.len < 900) {
                        size_t sl = bs_utf8_trunc_len(tmp.data, 150);
                        buf_puts(&d.directives, "- ");
                        for (size_t k = 0; k < sl; k++) buf_push_c(&d.directives, (tmp.data[k] == '\n' || tmp.data[k] == '\r') ? ' ' : tmp.data[k]);
                        buf_puts(&d.directives, sl < tmp.len ? "...\n" : "\n");
                    }
                }
            }
        } else if (!strcmp(role, "assistant")) {
            const Json *tcs = json_get(m, "tool_calls");
            for (size_t ti = 0; tcs && tcs->kind == J_ARR && ti < tcs->u.arr.len; ti++) {
                const Json *fn = json_get(tcs->u.arr.items[ti], "function");
                const char *nm = json_str(fn, "name", ""), *as = json_str(fn, "arguments", "");
                Json *av = (*as) ? json_parse(&a, as, strlen(as), NULL, 0) : NULL;
                if (!av) continue;
                const char *fp = json_str(av, "path", json_str(av, "file_path", NULL));
                if (!strcmp(nm, "read") || !strcmp(nm, "glob") || !strcmp(nm, "grep") || !strcmp(nm, "list_dir")) digest_add_file(&d, fp, 1);
                else if (!strcmp(nm, "write")) digest_add_file(&d, fp, 2);
                else if (!strcmp(nm, "edit")) digest_add_file(&d, fp, 4);
                else if (!strcmp(nm, "apply_patch")) digest_scan_patch(&d, json_str(av, "patch", ""));
                else if (!strcmp(nm, "bash")) digest_push_ring(d.cmds, &d.n_cmds, COMPACT_MAX_CMDS, json_str(av, "command", ""), 120);
                else if (!strcmp(nm, "run_code")) {
                    buf_clear(&tmp); buf_printf(&tmp, "run_code: %s", json_str(av, "code", ""));
                    digest_push_ring(d.cmds, &d.n_cmds, COMPACT_MAX_CMDS, tmp.data, 120);
                } else if (!strcmp(nm, "screen")) {
                    buf_clear(&tmp); buf_printf(&tmp, "screen(%s) %s", json_str(av, "action", ""), json_str(av, "command", json_str(av, "app", "")));
                    digest_push_ring(d.cmds, &d.n_cmds, COMPACT_MAX_CMDS, tmp.data, 120);
                } else if (!strcmp(nm, "todo_write")) {
                    const Json *td = json_get(av, "todos");
                    if (td && td->kind == J_ARR) { buf_clear(&d.todos); json_write(&d.todos, td); }
                }
            }
        } else if (!strcmp(role, "tool")) {
            const Json *cv = json_get(m, "content");
            if (cv && cv->kind == J_STR && is_tool_err_text(cv->u.str.s, cv->u.str.len))
                digest_push_ring(d.errs, &d.n_errs, COMPACT_MAX_ERRS, cv->u.str.s, 180);
        }
    }
    buf_free(&tmp); arena_free(&a);
    if (!d.todos.len && s->tctx.todos_json && s->tctx.todos_json[0]) buf_puts(&d.todos, s->tctx.todos_json);

    buf_printf(out, "Working directory: %s\n", s->tctx.cwd);
    if (d.prior.len) buf_printf(out, "Prior context:\n%s\n\n", d.prior.data);
    if (d.goal.len) buf_printf(out, "Initial user goal:\n%s\n\n", d.goal.data);
    if (d.directives.len) buf_printf(out, "User directives:\n%s\n", d.directives.data);
    if (d.n_files) { buf_puts(out, "Files touched:\n"); for (size_t i = 0; i < d.n_files; i++) buf_printf(out, "- %s [%s%s%s%s]\n", d.files[i], (d.ops[i] & 1) ? "R" : "", (d.ops[i] & 2) ? "W" : "", (d.ops[i] & 4) ? "E" : "", (d.ops[i] & 8) ? "P" : ""); buf_push_c(out, '\n'); }
    if (d.n_cmds) { buf_puts(out, "Commands run:\n"); for (size_t i = 0; i < d.n_cmds; i++) buf_printf(out, "- %s\n", d.cmds[i]); buf_push_c(out, '\n'); }
    if (d.n_errs) { buf_puts(out, "Errors/failures observed:\n"); for (size_t i = 0; i < d.n_errs; i++) buf_printf(out, "- %s\n", d.errs[i]); buf_push_c(out, '\n'); }
    if (d.todos.len) buf_printf(out, "Latest todos:\n%s\n\n", d.todos.data);
    buf_printf(out, "[Pre-compaction messages 0..%zu are stored in session %s; call chat_search(scope=\"current\") for exact quotes or tool outputs.]", cut - 1, s->session_id[0] ? s->session_id : "current");
    for (size_t i = 0; i < d.n_files; i++) free(d.files[i]);
    for (size_t i = 0; i < d.n_cmds; i++) free(d.cmds[i]);
    for (size_t i = 0; i < d.n_errs; i++) free(d.errs[i]);
    buf_free(&d.goal); buf_free(&d.prior); buf_free(&d.directives); buf_free(&d.todos);
}

int bs_native_compact(AgentSession *s) {
    if (!s || s->n_history <= COMPACT_KEEP_MIN) return 0;
    if (bs_agent_is_cancelled(s)) return -1;
    size_t cut = s->n_history - COMPACT_KEEP_MIN;
    while (cut > 0 && msg_is_role(s->history[cut], "tool")) cut--;
    if (cut == 0) return 0;
    int lrc = bs_agent_liveness_on_compact(s); if (lrc < 0) return lrc;
    size_t keep = s->n_history - cut, pre_est = s->prompt_floor_tokens + bs_agent_estimate_history_tokens(s);
    uint64_t pre_pt = s->last_stats.prompt_tokens;

    Buf digest, user_j; buf_init(&digest); buf_init(&user_j);
    build_forensic_digest(s, cut, &digest);
    bs_agent_write_user_msg(&user_j, digest.data, digest.len);
    const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(s->provider);
    const char *comp_key = (s->active_pin[0] && s->active_token[0]) ? s->active_token : bs_agent_resolve_key(s, s->provider);
    char *msgs[1] = { user_j.data };
    ChatResponse resp;
    bs_harness_cache_ui(s);
    const char *cm = s->effective_model[0] ? s->effective_model : s->model;
    int rc = llm_stream_chat_ex(&s->cfg, s->provider, cm, s->active_base_url, comp_key, api,
                                s->active_pin[0] ? s->active_pin : NULL,
                                "Summarize this structured engineering digest into 4 concise sections: "
                                "Goal, Completed, Open Issues, Next Step. Preserve exact file paths and commands. "
                                "Do not call any tools. Merge any prior summary instead of copying it verbatim.",
                                msgs, 1, NULL, "low", "", s->tctx.cancel_flag, NULL, NULL,
                                s->tctx.subagent_depth > 0, &resp);
    buf_free(&user_j);
    if (bs_agent_is_cancelled(s) || resp.err_code == LLM_INTERRUPTED) { chat_response_free(&resp); buf_free(&digest); return -1; }
    Buf stored, new_first, evd; buf_init(&stored); buf_init(&new_first); buf_init(&evd);
    buf_puts(&stored, "[Compacted context]\n");
    if (rc == 0 && resp.text.len > 0) { buf_puts(&stored, "## Executive Handoff\n"); buf_push(&stored, resp.text.data, bs_utf8_trunc_len(resp.text.data, 8192)); buf_puts(&stored, "\n\n"); }
    buf_puts(&stored, "## Verified Structured Index\n"); buf_push(&stored, digest.data, digest.len);
    chat_response_free(&resp); buf_free(&digest);

    bs_agent_write_user_msg(&new_first, stored.data, stored.len);
    for (size_t i = 0; i < cut; i++) free(s->history[i]);
    s->history[0] = buf_take(&new_first, NULL);
    memmove(&s->history[1], &s->history[cut], keep * sizeof(char *));
    s->n_history = 1 + keep; recompute_history_bytes(s); s->sanitized_up_to = 0; bs_agent_sanitize_history(s, false);
    size_t post_est = s->prompt_floor_tokens + bs_agent_estimate_history_tokens(s);
    if (pre_pt > 0 && pre_est > 0) { uint64_t sc = (uint64_t)(((double)pre_pt * (double)post_est) / (double)pre_est); s->last_stats.prompt_tokens = sc > (uint64_t)post_est ? sc : (uint64_t)post_est; } else s->last_stats.prompt_tokens = 0;
    s->last_stats.completion_tokens = 0;
    buf_puts(&evd, "{\"summary\":"); bs_jstr_n(&evd, stored.data, stored.len); buf_push_c(&evd, '}');
    bs_agent_append_session_str(s, "session/compact", evd.data);
    buf_free(&evd); buf_free(&stored); return 0;
}
