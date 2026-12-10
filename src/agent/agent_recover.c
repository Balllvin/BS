#include "agent_int.h"
#include <poll.h>

#define RECOVER_MAX_TOOL_BYTES 16384U

static bool is_valid_utf8_str(const char *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        if (c >= 0xC2 && c <= 0xDF && i + 1 < len && (s[i + 1] & 0xC0) == 0x80) { i += 2; continue; }
        if (c >= 0xE0 && c <= 0xEF && i + 2 < len && (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80) {
            if ((c == 0xE0 && (unsigned char)s[i + 1] < 0xA0) ||
                (c == 0xED && (unsigned char)s[i + 1] >= 0xA0)) return false;
            i += 3; continue;
        }
        if (c >= 0xF0 && c <= 0xF4 && i + 3 < len && (s[i + 1] & 0xC0) == 0x80 &&
            (s[i + 2] & 0xC0) == 0x80 && (s[i + 3] & 0xC0) == 0x80) {
            if ((c == 0xF0 && (unsigned char)s[i + 1] < 0x90) ||
                (c == 0xF4 && (unsigned char)s[i + 1] > 0x8F)) return false;
            i += 4; continue;
        }
        return false;
    }
    return true;
}

void bs_agent_sanitize_history(AgentSession *s, bool aggressive_trunc) {
    if (!s || s->n_history == 0) return;
    Arena a;
    arena_init(&a, 16384);
    bool have_tool_calls = false;

    for (size_t i = 0; i < s->n_history; i++) {
        char *raw = s->history[i];
        if (!raw || !raw[0]) {
            free(raw);
            s->history[i] = bs_strdup("{\"role\":\"user\",\"content\":\"[harness sanitized empty entry]\"}");
            have_tool_calls = false;
            continue;
        }
        arena_free(&a); arena_init(&a, 16384);
        Json *m = json_parse(&a, raw, strlen(raw), NULL, 0);
        if (!m || m->kind != J_OBJ) {
            free(raw);
            s->history[i] = bs_strdup("{\"role\":\"user\",\"content\":\"[harness sanitized malformed history entry]\"}");
            have_tool_calls = false;
            continue;
        }

        const char *role = json_str(m, "role", "user");
        bool needs_rewrite = !is_valid_utf8_str(raw, strlen(raw));

        if (!strcmp(role, "tool")) {
            Json *cv = json_get(m, "content");
            if (aggressive_trunc && cv && cv->kind == J_STR && cv->u.str.len > RECOVER_MAX_TOOL_BYTES) {
                Buf tr; buf_init(&tr);
                buf_push(&tr, cv->u.str.s, RECOVER_MAX_TOOL_BYTES);
                buf_puts(&tr, "\n... [truncated during recovery]");
                json_obj_set(&a, m, "content", json_new_str(&a, tr.data));
                buf_free(&tr);
                needs_rewrite = true;
            }
            if (!have_tool_calls) {
                const char *tcid = json_str(m, "tool_call_id", "call");
                const char *txt = (cv && cv->kind == J_STR && cv->u.str.s) ? cv->u.str.s : "";
                Buf umsg; buf_init(&umsg);
                buf_printf(&umsg, "[Previous tool output (%s)]\n%s", tcid, txt);
                Buf out; buf_init(&out);
                buf_puts(&out, "{\"role\":\"user\",\"content\":\"");
                json_escape_append(&out, umsg.data, umsg.len);
                buf_puts(&out, "\"}");
                buf_free(&umsg);
                free(s->history[i]);
                s->history[i] = buf_take(&out, NULL);
                continue;
            }
        } else if (!strcmp(role, "assistant")) {
            Json *tcs = json_get(m, "tool_calls");
            have_tool_calls = (tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0);
        } else {
            have_tool_calls = false;
        }

        if (needs_rewrite) {
            Buf out; buf_init(&out);
            json_write(&out, m);
            free(s->history[i]);
            s->history[i] = buf_take(&out, NULL);
        }
    }
    arena_free(&a);
}

void bs_agent_push_recovery_msg(AgentSession *s, const char *err_summary) {
    if (!s) return;
    Buf body, msg;
    buf_init(&body); buf_init(&msg);
    buf_printf(&body,
               "[Harness auto-recovery] The previous request/step hit an error: %.260s. "
               "History was automatically repaired/compacted so this thread continues without stopping. "
               "Diagnose or fix the underlying issue (including your own harness/tool call if needed) "
               "and continue fulfilling the user's request.",
               (err_summary && err_summary[0]) ? err_summary : "transient error");
    buf_puts(&msg, "{\"role\":\"user\",\"content\":");
    bs_agent_jstr_q(&msg, body.data, body.len);
    buf_push_c(&msg, '}');
    bs_agent_history_push(s, msg.data);
    buf_free(&body); buf_free(&msg);
}

bool bs_agent_sleep_interruptible(int ms, volatile sig_atomic_t *cancel_flag) {
    for (int rem = ms; rem > 0; ) {
        if (cancel_flag && *cancel_flag) return false;
        int sl = rem > 50 ? 50 : rem;
        poll(NULL, 0, sl);
        rem -= sl;
    }
    return !(cancel_flag && *cancel_flag);
}

bool bs_agent_recover_llm_error(AgentSession *s, LlmErrorCode *final_code, char *final_err,
                                size_t err_cap, int consec_errs, bool *compacted_retry) {
    char sm[192];
    snprintf(sm, sizeof(sm), "auto-recovering (%d/6): %.120s", consec_errs, final_err);
    bs_agent_emit_ev(s, "status", sm, NULL, NULL, true);
    if (consec_errs > 6) return false;
    if (*final_code == LLM_CONTEXT_EXCEEDED) {
        if (!*compacted_retry) { *compacted_retry = true; agent_compact(s); }
        else if (s->n_history > 4) {
            size_t drop = s->n_history / 2;
            for (size_t k = 0; k < drop; k++) free(s->history[k]);
            memmove(s->history, s->history + drop, (s->n_history - drop) * sizeof(char *));
            s->n_history -= drop;
            bs_agent_sanitize_history(s, true);
        }
        return true;
    }
    if (*final_code == LLM_MODEL_ERROR || *final_code == LLM_NO_IMAGE_INPUT) {
        bs_agent_sanitize_history(s, consec_errs >= 2);
        bs_agent_push_recovery_msg(s, final_err);
        return true;
    }
    bs_agent_sanitize_history(s, false);
    int delay = 200 * (1 << (consec_errs - 1));
    if (!bs_agent_sleep_interruptible(delay, s->tctx.cancel_flag)) {
        *final_code = LLM_INTERRUPTED;
        snprintf(final_err, err_cap, "interrupted");
        return false;
    }
    return true;
}

char *bs_agent_push_user_turn_msg(AgentSession *s, size_t turn_num, const char *prompt,
                                  const ImageAttachment *imgs, size_t n_imgs) {
    Buf user_msg; buf_init(&user_msg);
    if (n_imgs == 0) {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":");
        bs_agent_jstr_q(&user_msg, prompt, strlen(prompt));
        buf_push_c(&user_msg, '}');
    } else {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":");
        bs_agent_jstr_q(&user_msg, prompt, strlen(prompt));
        buf_push_c(&user_msg, '}');
        for (size_t i = 0; i < n_imgs; i++) {
            if (imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf")) {
                const char *bn = imgs[i].path ? strrchr(imgs[i].path, '/') : NULL;
                const char *fn = (bn && bn[1]) ? bn + 1 : (imgs[i].path && imgs[i].path[0] ? imgs[i].path : "document.pdf");
                buf_puts(&user_msg, ",{\"type\":\"file\",\"file\":{\"filename\":");
                bs_agent_jstr_q(&user_msg, fn, strlen(fn));
                buf_printf(&user_msg, ",\"file_data\":\"data:application/pdf;base64,%s\"}}", imgs[i].b64);
            } else {
                buf_printf(&user_msg, ",{\"type\":\"image_url\",\"image_url\":{\"url\":\"data:%s;base64,%s\"}}",
                           imgs[i].mime, imgs[i].b64);
            }
        }
        buf_puts(&user_msg, "]}");
    }
    bs_agent_history_push(s, user_msg.data);
    char *ptr = s->history[s->n_history - 1];
    buf_free(&user_msg);

    Buf ev_u; buf_init(&ev_u);
    buf_printf(&ev_u, "{\"turn\":%zu,\"source\":{\"kind\":\"user\"},\"content\":", turn_num);
    bs_agent_jstr_q(&ev_u, prompt, strlen(prompt));
    buf_push_c(&ev_u, '}');
    bs_agent_append_session_str(s, "user/message", ev_u.data);
    buf_free(&ev_u);
    return ptr;
}
