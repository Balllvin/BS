#include "bs_agent.h"

#define RECOVER_MAX_TOOL_BYTES 16384U
#define COMPACT_KEEP_MIN 6U
#define COMPACT_MAX_FILES 48U
#define COMPACT_MAX_CMDS 12U
#define COMPACT_MAX_ERRS 8U
#define SCREENSHOT_ATTACH_TEXT "[screen screenshot attached]"
#define SCREENSHOT_MSG_PREFIX "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":\"[screen screenshot attached]\""

static size_t utf8_trunc_len(const char *s, size_t max_b) {
    if (!s) return 0;
    size_t n = strlen(s);
    if (n <= max_b) return n;
    for (n = max_b; n > 0 && ((unsigned char)s[n] & 0xC0U) == 0x80U; n--) {}
    return n;
}
static void recompute_history_bytes(AgentSession *s) {
    size_t tot = 0;
    for (size_t i = 0; i < s->n_history; i++) tot += s->history[i] ? strlen(s->history[i]) : 0;
    s->history_bytes = tot;
}
static void replace_history_entry(AgentSession *s, size_t idx, char *new_str, size_t new_len) {
    if (s->history[idx]) {
        size_t old_len = strlen(s->history[idx]);
        s->history_bytes = (s->history_bytes >= old_len) ? (s->history_bytes - old_len) : 0;
        free(s->history[idx]);
    }
    s->history[idx] = new_str;
    s->history_bytes += new_len;
}
void bs_agent_history_push(AgentSession *s, const char *json_msg) {
    if (!s || !json_msg) return;
    if (s->n_history == s->cap_history) {
        s->cap_history = s->cap_history ? s->cap_history * 2 : 32;
        void *np = realloc(s->history, s->cap_history * sizeof(char *));
        if (!np) abort();
        s->history = (char **)np;
    }
    size_t len = strlen(json_msg);
    char *copy = (char *)malloc(len + 1);
    if (!copy) abort();
    memcpy(copy, json_msg, len + 1);
    s->history[s->n_history++] = copy;
    s->history_bytes += len;
}
void bs_agent_history_clear(AgentSession *s) {
    if (!s) return;
    for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history); s->history = NULL;
    s->n_history = s->cap_history = s->history_bytes = s->sanitized_up_to = 0;
}
size_t bs_agent_estimate_history_tokens(const AgentSession *s) { return s ? (s->history_bytes / 4) : 0; }
size_t bs_agent_compact_trigger_tokens(const AgentSession *s, size_t cw) {
    if (!s || s->cfg.compact_threshold == 0 || cw == 0) return 0;
    size_t t = s->cfg.compact_threshold;
    if (t <= 100) return (cw * t) / 100;
    size_t cap = (cw > 8192) ? (cw - 8192) : cw;
    return t > cap ? cap : t;
}
size_t bs_agent_current_tokens(const AgentSession *s) {
    if (!s) return 0;
    size_t est = bs_agent_estimate_history_tokens(s);
    if (s->last_stats.prompt_tokens > 0) {
        uint64_t tot = s->last_stats.prompt_tokens + s->last_stats.completion_tokens;
        size_t act = (tot > (uint64_t)SIZE_MAX) ? SIZE_MAX : (size_t)tot;
        return act > est ? act : est;
    }
    return est;
}

void bs_agent_evict_turn_blobs(AgentSession *s, const char *prompt, char *user_msg_ptr,
                               size_t n_imgs, char **transient_imgs, size_t n_transient_imgs) {
    if (n_imgs > 0 && user_msg_ptr && prompt) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == user_msg_ptr) {
                Buf slim; buf_init(&slim);
                buf_puts(&slim, "{\"role\":\"user\",\"content\":");
                bs_agent_jstr_q(&slim, prompt, strlen(prompt));
                buf_push_c(&slim, '}');
                size_t nlen = slim.len;
                replace_history_entry(s, hi, buf_take(&slim, NULL), nlen);
                break;
            }
        }
    }
    size_t pfx_len = strlen(SCREENSHOT_MSG_PREFIX);
    static const char k_shot[] = "{\"role\":\"user\",\"content\":\"" SCREENSHOT_ATTACH_TEXT "\"}";
    for (size_t ti = 0; ti < n_transient_imgs; ti++) {
        for (size_t hi = 0; hi < s->n_history; hi++) {
            if (s->history[hi] == transient_imgs[ti] &&
                !strncmp(s->history[hi], SCREENSHOT_MSG_PREFIX, pfx_len)) {
                replace_history_entry(s, hi, bs_strdup(k_shot), sizeof(k_shot) - 1);
                break;
            }
        }
    }
    free(transient_imgs);
}

static bool is_valid_utf8_str(const char *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x80) { i++; continue; }
        if (c >= 0xC2 && c <= 0xDF && i + 1 < len && (s[i + 1] & 0xC0) == 0x80) { i += 2; continue; }
        if (c >= 0xE0 && c <= 0xEF && i + 2 < len && (s[i + 1] & 0xC0) == 0x80 && (s[i + 2] & 0xC0) == 0x80) {
            if ((c == 0xE0 && (unsigned char)s[i + 1] < 0xA0) || (c == 0xED && (unsigned char)s[i + 1] >= 0xA0)) return false;
            i += 3; continue;
        }
        if (c >= 0xF0 && c <= 0xF4 && i + 3 < len && (s[i + 1] & 0xC0) == 0x80 &&
            (s[i + 2] & 0xC0) == 0x80 && (s[i + 3] & 0xC0) == 0x80) {
            if ((c == 0xF0 && (unsigned char)s[i + 1] < 0x90) || (c == 0xF4 && (unsigned char)s[i + 1] > 0x8F)) return false;
            i += 4; continue;
        }
        return false;
    }
    return true;
}

void bs_agent_sanitize_history(AgentSession *s, bool aggressive_trunc) {
    if (!s || s->n_history == 0) return;
    size_t start = aggressive_trunc ? 0 : s->sanitized_up_to;
    if (start >= s->n_history) return;

    Arena a; arena_init(&a, 16384);
    bool have_tool_calls = false;
    if (start > 0 && s->history[start - 1]) {
        Json *pm = json_parse(&a, s->history[start - 1], strlen(s->history[start - 1]), NULL, 0);
        const char *pr = (pm && pm->kind == J_OBJ) ? json_str(pm, "role", "") : "";
        if (!strcmp(pr, "tool")) have_tool_calls = true;
        else if (!strcmp(pr, "assistant")) {
            Json *tcs = json_get(pm, "tool_calls");
            have_tool_calls = (tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0);
        }
    }

    static const char k_emp[] = "{\"role\":\"user\",\"content\":\"[harness sanitized empty entry]\"}";
    static const char k_mal[] = "{\"role\":\"user\",\"content\":\"[harness sanitized malformed history entry]\"}";
    for (size_t i = start; i < s->n_history; i++) {
        char *raw = s->history[i];
        if (!raw || !raw[0]) {
            replace_history_entry(s, i, bs_strdup(k_emp), sizeof(k_emp) - 1);
            have_tool_calls = false; continue;
        }
        arena_free(&a); arena_init(&a, 16384);
        size_t rlen = strlen(raw);
        Json *m = json_parse(&a, raw, rlen, NULL, 0);
        if (!m || m->kind != J_OBJ) {
            replace_history_entry(s, i, bs_strdup(k_mal), sizeof(k_mal) - 1);
            have_tool_calls = false; continue;
        }
        const char *role = json_str(m, "role", "user");
        bool needs_rewrite = !is_valid_utf8_str(raw, rlen);
        if (!strcmp(role, "tool")) {
            Json *cv = json_get(m, "content");
            if (aggressive_trunc && cv && cv->kind == J_STR && cv->u.str.len > RECOVER_MAX_TOOL_BYTES) {
                Buf tr; buf_init(&tr);
                buf_push(&tr, cv->u.str.s, utf8_trunc_len(cv->u.str.s, RECOVER_MAX_TOOL_BYTES));
                buf_puts(&tr, "\n... [truncated during recovery]");
                json_obj_set(&a, m, "content", json_new_str(&a, tr.data));
                buf_free(&tr); needs_rewrite = true;
            }
            if (!have_tool_calls) {
                const char *tcid = json_str(m, "tool_call_id", "call");
                const char *txt = (cv && cv->kind == J_STR && cv->u.str.s) ? cv->u.str.s : "";
                Buf umsg, out; buf_init(&umsg); buf_init(&out);
                buf_printf(&umsg, "[Previous tool output (%s)]\n%s", tcid, txt);
                buf_puts(&out, "{\"role\":\"user\",\"content\":");
                bs_agent_jstr_q(&out, umsg.data, umsg.len); buf_push_c(&out, '}');
                buf_free(&umsg);
                size_t nlen = out.len;
                replace_history_entry(s, i, buf_take(&out, NULL), nlen);
                continue;
            }
        } else if (!strcmp(role, "assistant")) {
            Json *tcs = json_get(m, "tool_calls");
            have_tool_calls = (tcs && tcs->kind == J_ARR && tcs->u.arr.len > 0);
        } else { have_tool_calls = false; }
        if (needs_rewrite) {
            Buf out; buf_init(&out); json_write(&out, m);
            size_t nlen = out.len; replace_history_entry(s, i, buf_take(&out, NULL), nlen);
        }
    }
    arena_free(&a);
    if (!aggressive_trunc) s->sanitized_up_to = s->n_history;
}

void bs_agent_push_recovery_msg(AgentSession *s, const char *err_summary) {
    if (!s) return;
    Buf body, msg; buf_init(&body); buf_init(&msg);
    buf_printf(&body,
               "[Harness auto-recovery] The previous request/step hit an error: %.260s. "
               "History was automatically repaired/compacted so this thread continues without stopping. "
               "Diagnose or fix the underlying issue (including your own harness/tool call if needed) "
               "and continue fulfilling the user's request.",
               (err_summary && err_summary[0]) ? err_summary : "transient error");
    buf_puts(&msg, "{\"role\":\"user\",\"content\":");
    bs_agent_jstr_q(&msg, body.data, body.len); buf_push_c(&msg, '}');
    bs_agent_history_push(s, msg.data);
    buf_free(&body); buf_free(&msg);
}

bool bs_agent_sleep_interruptible(int ms, volatile sig_atomic_t *cancel_flag) {
    for (int rem = ms; rem > 0; ) {
        if (cancel_flag && *cancel_flag) return false;
        int sl = rem > 50 ? 50 : rem;
        poll(NULL, 0, sl); rem -= sl;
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
            recompute_history_bytes(s); s->sanitized_up_to = 0;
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
    if (!bs_agent_sleep_interruptible(200 * (1 << (consec_errs - 1)), s->tctx.cancel_flag)) {
        *final_code = LLM_INTERRUPTED; snprintf(final_err, err_cap, "interrupted");
        return false;
    }
    return true;
}

char *bs_agent_push_user_turn_msg(AgentSession *s, size_t turn_num, const char *prompt,
                                  const ImageAttachment *imgs, size_t n_imgs) {
    Buf user_msg; buf_init(&user_msg);
    if (n_imgs == 0) {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":");
        bs_agent_jstr_q(&user_msg, prompt, strlen(prompt)); buf_push_c(&user_msg, '}');
    } else {
        buf_puts(&user_msg, "{\"role\":\"user\",\"content\":[{\"type\":\"text\",\"text\":");
        bs_agent_jstr_q(&user_msg, prompt, strlen(prompt)); buf_push_c(&user_msg, '}');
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
    bs_agent_jstr_q(&ev_u, prompt, strlen(prompt)); buf_push_c(&ev_u, '}');
    bs_agent_append_session_str(s, "user/message", ev_u.data);
    buf_free(&ev_u);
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
    size_t len = utf8_trunc_len(s, max_b), slen = strlen(s);
    char *copy = (char *)malloc(len + 4);
    if (!copy) abort();
    memcpy(copy, s, len);
    if (slen > len) memcpy(copy + len, "...", 4); else copy[len] = '\0';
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
static void extract_user_text(const Json *val, Buf *out) {
    if (!val) return;
    if (val->kind == J_STR && val->u.str.s) { buf_push(out, val->u.str.s, val->u.str.len); return; }
    for (size_t i = 0; val->kind == J_ARR && i < val->u.arr.len; i++) {
        const Json *it = val->u.arr.items[i]; const char *tp = json_str(it, "type", "");
        if (!strcmp(tp, "text") || !strcmp(tp, "input_text")) {
            const char *t = json_str(it, "text", NULL);
            if (t && *t) { if (out->len) buf_push_c(out, '\n'); buf_puts(out, t); }
        }
    }
}
static bool is_tool_err_text(const char *s, size_t len) {
    if (!s || !len) return false;
    if (!strncmp(s, "[exit ", 6) && atoi(s + 6) != 0) return true;
    return bs_fast_memmem_ci(s, len, "error:", 6) || bs_fast_memmem_ci(s, len, "failed", 6) ||
           bs_fast_memmem_ci(s, len, "rejected:", 9) || bs_fast_memmem_ci(s, len, "tool disabled:", 14) ||
           bs_fast_memmem_ci(s, len, "\"ok\":false", 10);
}
static bool msg_is_tool_role(const char *raw_json) {
    if (!raw_json) return false;
    Arena a; arena_init(&a, 2048);
    Json *m = json_parse(&a, raw_json, strlen(raw_json), NULL, 0);
    bool is_t = m && m->kind == J_OBJ && !strcmp(json_str(m, "role", ""), "tool");
    arena_free(&a); return is_t;
}

static void build_forensic_digest(const AgentSession *s, size_t cut, Buf *out) {
    CompactDigest d = {0};
    buf_init(&d.goal); buf_init(&d.prior); buf_init(&d.directives); buf_init(&d.todos);
    Arena a; arena_init(&a, 16384);

    for (size_t i = 0; i < cut; i++) {
        const char *raw = s->history[i];
        if (!raw || !*raw) continue;
        arena_free(&a); arena_init(&a, 16384);
        Json *m = json_parse(&a, raw, strlen(raw), NULL, 0);
        if (!m || m->kind != J_OBJ) continue;
        const char *role = json_str(m, "role", "");
        if (!strcmp(role, "user")) {
            Buf ut; buf_init(&ut); extract_user_text(json_get(m, "content"), &ut);
            if (ut.len > 0) {
                if (!strncmp(ut.data, "[Compacted context]", 19) || !strncmp(ut.data, "[Previous conversation summary]", 31)) {
                    if (!d.prior.len) buf_push(&d.prior, ut.data, utf8_trunc_len(ut.data, 600));
                } else if (strncmp(ut.data, "[Harness auto-recovery]", 23) &&
                           strncmp(ut.data, "[screen screenshot attached]", 28) &&
                           strncmp(ut.data, "[Previous tool output", 21) && strcmp(ut.data, "Continue.")) {
                    if (!d.goal.len) { buf_push(&d.goal, ut.data, utf8_trunc_len(ut.data, 500)); }
                    else if (d.directives.len < 900) {
                        size_t sl = utf8_trunc_len(ut.data, 150);
                        buf_puts(&d.directives, "- ");
                        for (size_t k = 0; k < sl; k++) buf_push_c(&d.directives, (ut.data[k] == '\n' || ut.data[k] == '\r') ? ' ' : ut.data[k]);
                        buf_puts(&d.directives, sl < ut.len ? "...\n" : "\n");
                    }
                }
            }
            buf_free(&ut);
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
                    Buf b; buf_init(&b); buf_printf(&b, "run_code: %s", json_str(av, "code", ""));
                    digest_push_ring(d.cmds, &d.n_cmds, COMPACT_MAX_CMDS, b.data, 120); buf_free(&b);
                } else if (!strcmp(nm, "screen")) {
                    Buf b; buf_init(&b); buf_printf(&b, "screen(%s) %s", json_str(av, "action", ""), json_str(av, "command", json_str(av, "app", "")));
                    digest_push_ring(d.cmds, &d.n_cmds, COMPACT_MAX_CMDS, b.data, 120); buf_free(&b);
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
    arena_free(&a);
    if (!d.todos.len && s->tctx.todos_json && s->tctx.todos_json[0]) buf_puts(&d.todos, s->tctx.todos_json);

    buf_printf(out, "Working directory: %s\n", s->tctx.cwd);
    if (d.prior.len) buf_printf(out, "Prior context:\n%s\n\n", d.prior.data);
    if (d.goal.len) buf_printf(out, "Initial user goal:\n%s\n\n", d.goal.data);
    if (d.directives.len) buf_printf(out, "User directives:\n%s\n", d.directives.data);
    if (d.n_files) {
        buf_puts(out, "Files touched:\n");
        for (size_t i = 0; i < d.n_files; i++)
            buf_printf(out, "- %s [%s%s%s%s]\n", d.files[i], (d.ops[i] & 1) ? "R" : "",
                       (d.ops[i] & 2) ? "W" : "", (d.ops[i] & 4) ? "E" : "", (d.ops[i] & 8) ? "P" : "");
        buf_push_c(out, '\n');
    }
    if (d.n_cmds) {
        buf_puts(out, "Commands run:\n");
        for (size_t i = 0; i < d.n_cmds; i++) buf_printf(out, "- %s\n", d.cmds[i]);
        buf_push_c(out, '\n');
    }
    if (d.n_errs) {
        buf_puts(out, "Errors/failures observed:\n");
        for (size_t i = 0; i < d.n_errs; i++) buf_printf(out, "- %s\n", d.errs[i]);
        buf_push_c(out, '\n');
    }
    if (d.todos.len) buf_printf(out, "Latest todos:\n%s\n\n", d.todos.data);
    buf_printf(out, "[Pre-compaction messages 0..%zu are stored in session %s; call chat_search(scope=\"current\") for exact quotes or tool outputs.]",
               cut - 1, s->session_id[0] ? s->session_id : "current");
    for (size_t i = 0; i < d.n_files; i++) free(d.files[i]);
    for (size_t i = 0; i < d.n_cmds; i++) free(d.cmds[i]);
    for (size_t i = 0; i < d.n_errs; i++) free(d.errs[i]);
    buf_free(&d.goal); buf_free(&d.prior); buf_free(&d.directives); buf_free(&d.todos);
}

int agent_compact(AgentSession *s) {
    if (!s || s->n_history <= COMPACT_KEEP_MIN) return 0;
    size_t cut = s->n_history - COMPACT_KEEP_MIN;
    while (cut > 0 && msg_is_tool_role(s->history[cut])) cut--;
    if (cut == 0) return 0;
    size_t keep = s->n_history - cut;

    Buf digest, user_j; buf_init(&digest); buf_init(&user_j);
    build_forensic_digest(s, cut, &digest);
    buf_puts(&user_j, "{\"role\":\"user\",\"content\":");
    bs_agent_jstr_q(&user_j, digest.data, digest.len); buf_push_c(&user_j, '}');

    if (!s->cached_key_prov || strcmp(s->cached_key_prov, s->provider) != 0) {
        free(s->cached_key_prov); free(s->cached_key_val);
        s->cached_key_prov = bs_strdup(s->provider);
        s->cached_key_val = get_api_key(&s->cfg, s->provider);
    }
    const ProviderConfig *pc = config_find_provider(&s->cfg, s->provider);
    const char *api = (pc && pc->api) ? pc->api : provider_preset_api(s->provider);
    const char *comp_key = (s->active_pin[0] && s->active_token[0]) ? s->active_token : s->cached_key_val;
    char *msgs[1] = { user_j.data };
    ChatResponse resp;
    int rc = llm_stream_chat(&s->cfg, s->provider, s->model, s->active_base_url, comp_key, api,
                             s->active_pin[0] ? s->active_pin : NULL,
                             "Summarize this structured engineering digest into 4 concise sections: "
                             "Goal, Completed, Open Issues, Next Step. Preserve exact file paths and commands.",
                             msgs, 1, NULL, "low", "", s->tctx.cancel_flag, NULL, NULL, &resp);
    buf_free(&user_j);

    Buf stored, new_first, evd; buf_init(&stored); buf_init(&new_first); buf_init(&evd);
    buf_puts(&stored, "[Compacted context]\n");
    if (rc == 0 && resp.text.len > 0) {
        buf_puts(&stored, "## Executive Handoff\n");
        buf_push(&stored, resp.text.data, resp.text.len);
        buf_puts(&stored, "\n\n");
    }
    buf_puts(&stored, "## Verified Structured Index\n");
    buf_push(&stored, digest.data, digest.len);
    chat_response_free(&resp); buf_free(&digest);

    buf_puts(&new_first, "{\"role\":\"user\",\"content\":");
    bs_agent_jstr_q(&new_first, stored.data, stored.len); buf_push_c(&new_first, '}');
    for (size_t i = 0; i < cut; i++) free(s->history[i]);
    s->history[0] = buf_take(&new_first, NULL);
    memmove(&s->history[1], &s->history[cut], keep * sizeof(char *));
    s->n_history = 1 + keep;
    recompute_history_bytes(s);
    s->sanitized_up_to = 0;
    s->last_stats.prompt_tokens = 0;
    s->last_stats.completion_tokens = 0;

    buf_puts(&evd, "{\"summary\":"); bs_agent_jstr_q(&evd, stored.data, stored.len); buf_push_c(&evd, '}');
    bs_agent_append_session_str(s, "session/compact", evd.data);
    buf_free(&evd); buf_free(&stored);
    return 0;
}
