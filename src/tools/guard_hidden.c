#include "guard_int.h"

typedef struct {
    char *delim;
    bool strip;
    size_t cmd_idx;
} PendingHeredoc;

typedef struct {
    LexResult *out;
    LexCmd cmd;
    Buf word;
    bool has_word;
    bool next_redir;
    bool next_herestr;
    PendingHeredoc *ph;
    size_t n_ph;
    size_t cap_ph;
} LexCtx;

void *guard_vec_grow(void *p, size_t *cap, size_t elem_sz, size_t init_cap) {
    size_t ncap = *cap ? (*cap * 2) : init_cap;
    void *np = realloc(p, ncap * elem_sz);
    if (!np) abort();
    *cap = ncap;
    return np;
}

void guard_sv_push_n(StrVec *v, const char *s, size_t len) {
    if (v->len >= v->cap) v->items = (char **)guard_vec_grow(v->items, &v->cap, sizeof(char *), 8);
    char *copy = (char *)malloc(len + 1);
    if (!copy) abort();
    if (len > 0) memcpy(copy, s, len);
    copy[len] = '\0';
    v->items[v->len++] = copy;
}

void guard_sv_push(StrVec *v, const char *s) {
    guard_sv_push_n(v, s, strlen(s));
}

void guard_sv_free(StrVec *v) {
    for (size_t i = 0; i < v->len; i++) free(v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static void lex_cmd_free(LexCmd *c) {
    guard_sv_free(&c->words);
    guard_sv_free(&c->redirects);
    guard_sv_free(&c->heredocs);
    guard_sv_free(&c->herestrings);
}

void guard_lex_result_free(LexResult *r) {
    for (size_t i = 0; i < r->n_cmds; i++) lex_cmd_free(&r->cmds[i]);
    free(r->cmds);
    guard_sv_free(&r->inner);
    guard_sv_free(&r->unknowns);
}

static bool match_backtick(const char *s, size_t j, size_t n, size_t *out_end) {
    for (; j < n; j++) {
        if (s[j] == '\\') j++;
        else if (s[j] == '`') { *out_end = j; return true; }
    }
    return false;
}

static bool match_delim(const char *s, size_t j, size_t n, bool dq, size_t *out_end) {
    for (size_t depth = 1, end = 0; j < n;) {
        char c = s[j];
        if (c == '\\') { j += 2; continue; }
        if (dq && c == '"') { *out_end = j; return true; }
        if (!dq && c == '\'') {
            const char *p = (const char *)memchr(s + j + 1, '\'', n - j - 1);
            if (!p) return false;
            j = (size_t)(p - s) + 1;
        } else if (!dq && c == '"') {
            if (!match_delim(s, j + 1, n, true, &end)) return false;
            j = end + 1;
        } else if (c == '`') {
            if (!match_backtick(s, j + 1, n, &end)) return false;
            j = end + 1;
        } else if (dq && c == '$' && j + 1 < n && s[j + 1] == '(') {
            if (!match_delim(s, j + 2, n, false, &end)) return false;
            j = end;
        } else if (!dq && c == '(') {
            depth++;
            j++;
        } else if (!dq && c == ')' && --depth == 0) {
            *out_end = j + 1;
            return true;
        } else {
            j++;
        }
    }
    return false;
}

static size_t scan_var_end(const char *s, size_t j, size_t n) {
    if (!isalpha((unsigned char)s[j]) && s[j] != '_') return j + 1;
    while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
    return j;
}

static bool lex_backtick(const char *s, size_t i, size_t n, Buf *out, StrVec *inner, size_t *next_i) {
    size_t e = 0;
    if (!match_backtick(s, i + 1, n, &e)) return false;
    Buf b;
    buf_init(&b);
    for (size_t k = i + 1; k < e; k++) {
        if (s[k] == '\\' && k + 1 < e && s[k + 1] == '`') buf_push_c(&b, s[++k]);
        else buf_push_c(&b, s[k]);
    }
    guard_sv_push_n(inner, b.data ? b.data : "", b.len);
    buf_free(&b);
    buf_puts(out, GUARD_DYN_MARK);
    *next_i = e + 1;
    return true;
}

static void unquote_double(const char *s, size_t n, Buf *out, StrVec *inner) {
    for (size_t i = 0; i < n;) {
        char c = s[i];
        size_t end = 0;
        if (c == '\\') {
            if (i + 1 < n && strchr("$`\"\\\n", s[i + 1])) { buf_push_c(out, s[i + 1]); i += 2; }
            else { buf_push_c(out, '\\'); i++; }
        } else if (c == '$' && i + 1 < n && s[i + 1] == '(' && !(i + 2 < n && s[i + 2] == '(')) {
            if (match_delim(s, i + 2, n, false, &end)) {
                guard_sv_push_n(inner, s + i + 2, end - 1 - (i + 2));
                i = end;
            } else {
                size_t depth = 1, j = i + 2;
                while (j < n && depth > 0) { depth += (s[j] == '(') - (s[j] == ')'); j++; }
                guard_sv_push_n(inner, s + i + 2, (j > i + 2 ? j - 1 : i + 2) - (i + 2));
                i = j;
            }
            buf_puts(out, GUARD_DYN_MARK);
        } else if (c == '`' && lex_backtick(s, i, n, out, inner, &end)) {
            i = end;
        } else if (c == '$' && i + 1 < n && (isalnum((unsigned char)s[i + 1]) || strchr("_{@*#?", s[i + 1]))) {
            size_t j = i + 1;
            if (s[j] == '{') {
                const char *p = (const char *)memchr(s + j, '}', n - j);
                j = p ? (size_t)(p - s) + 1 : n;
            } else {
                j = scan_var_end(s, j, n);
            }
            buf_puts(out, GUARD_DYN_MARK);
            i = j;
        } else {
            buf_push_c(out, c);
            i++;
        }
    }
}

static void lex_push_word(LexCtx *cx) {
    if (!cx->has_word) return;
    StrVec *dst = cx->next_redir ? &cx->cmd.redirects
                : cx->next_herestr ? &cx->cmd.herestrings
                : &cx->cmd.words;
    guard_sv_push_n(dst, cx->word.data ? cx->word.data : "", cx->word.len);
    cx->next_redir = cx->next_herestr = cx->has_word = false;
    buf_clear(&cx->word);
}

static void lex_end_cmd(LexCtx *cx, bool pipe_out) {
    lex_push_word(cx);
    if (cx->cmd.words.len || cx->cmd.redirects.len || cx->cmd.heredocs.len) {
        if (cx->out->n_cmds >= cx->out->cap_cmds) {
            cx->out->cmds = (LexCmd *)guard_vec_grow(cx->out->cmds, &cx->out->cap_cmds, sizeof(LexCmd), 8);
        }
        size_t idx = cx->out->n_cmds;
        cx->out->cmds[cx->out->n_cmds++] = cx->cmd;
        for (size_t k = 0; k < cx->n_ph; k++) {
            if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = idx;
        }
    } else {
        lex_cmd_free(&cx->cmd);
        for (size_t k = 0; k < cx->n_ph; k++) {
            if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = SIZE_MAX - 1;
        }
    }
    memset(&cx->cmd, 0, sizeof(cx->cmd));
    cx->cmd.piped_into = pipe_out;
}

static size_t lex_read_heredocs(LexCtx *cx, const char *src, size_t i, size_t n) {
    for (size_t k = 0; k < cx->n_ph; k++) {
        Buf body;
        buf_init(&body);
        bool found = false;
        size_t dlen = strlen(cx->ph[k].delim);
        while (i < n) {
            const char *nl = (const char *)memchr(src + i, '\n', n - i);
            size_t e = nl ? (size_t)(nl - src) : n, llen = e - i, clen = llen;
            const char *line = src + i, *cmp = line;
            i = (e < n) ? e + 1 : n;
            if (cx->ph[k].strip) while (clen > 0 && *cmp == '\t') { cmp++; clen--; }
            if (clen == dlen && memcmp(cmp, cx->ph[k].delim, dlen) == 0) { found = true; break; }
            if (body.len > 0) buf_push_c(&body, '\n');
            buf_push(&body, line, llen);
        }
        if (!found) {
            char msg[128];
            snprintf(msg, sizeof(msg), "heredoc %.64s is not closed", cx->ph[k].delim);
            guard_sv_push(&cx->out->unknowns, msg);
        }
        if (cx->ph[k].cmd_idx < cx->out->n_cmds) {
            guard_sv_push_n(&cx->out->cmds[cx->ph[k].cmd_idx].heredocs,
                            body.data ? body.data : "", body.len);
        }
        buf_free(&body);
        free(cx->ph[k].delim);
    }
    cx->n_ph = 0;
    return i;
}

static size_t lex_paren_subst(LexCtx *cx, const char *src, size_t start, size_t n,
                              const char *err, bool dyn) {
    size_t e = 0;
    if (!match_delim(src, start, n, false, &e)) {
        guard_sv_push(&cx->out->unknowns, err);
        return n;
    }
    guard_sv_push_n(&cx->out->inner, src + start, e - 1 - start);
    if (dyn) { cx->has_word = true; buf_puts(&cx->word, GUARD_DYN_MARK); }
    return e;
}

static size_t lex_dollar(LexCtx *cx, const char *src, size_t i, size_t n) {
    if (i + 2 < n && src[i + 1] == '(' && src[i + 2] == '(') {
        size_t e = 0;
        if (!match_delim(src, i + 2, n, false, &e)) {
            guard_sv_push(&cx->out->unknowns, "unbalanced $(( ))");
            return n;
        }
        cx->has_word = true;
        buf_push_c(&cx->word, '0');
        return (e < n && src[e] == ')') ? e + 1 : e;
    }
    if (i + 1 < n && src[i + 1] == '(') {
        return lex_paren_subst(cx, src, i + 2, n, "unbalanced $( )", true);
    }
    if (i + 1 < n && src[i + 1] == '{') {
        const char *p = (const char *)memchr(src + i + 2, '}', n - i - 2);
        if (!p) { guard_sv_push(&cx->out->unknowns, "unbalanced ${ }"); return n; }
        cx->has_word = true;
        buf_puts(&cx->word, GUARD_DYN_MARK);
        return (size_t)(p - src) + 1;
    }
    if (i + 1 < n && src[i + 1] == '\'') {
        size_t j = i + 2;
        for (cx->has_word = true; j < n && src[j] != '\'';) {
            if (src[j] == '\\' && j + 1 < n) { buf_push_c(&cx->word, src[j + 1]); j += 2; }
            else buf_push_c(&cx->word, src[j++]);
        }
        if (j < n) return j + 1;
        guard_sv_push(&cx->out->unknowns, "unbalanced $'");
        return n;
    }
    if (i + 1 < n && (isalnum((unsigned char)src[i + 1]) || strchr("_@*#?$!-", src[i + 1]))) {
        cx->has_word = true;
        buf_puts(&cx->word, GUARD_DYN_MARK);
        return scan_var_end(src, i + 1, n);
    }
    cx->has_word = true;
    buf_push_c(&cx->word, '$');
    return i + 1;
}

static size_t lex_redir(LexCtx *cx, const char *src, size_t i, size_t n) {
    bool num = cx->has_word && cx->word.len > 0;
    for (size_t k = 0; num && k < cx->word.len; k++) num = isdigit((unsigned char)cx->word.data[k]);
    if (cx->has_word && !num) lex_push_word(cx);
    else { buf_clear(&cx->word); cx->has_word = false; }

    if (i + 2 < n && src[i] == '<' && src[i + 1] == '<' && src[i + 2] == '<') {
        cx->next_herestr = true;
        return i + 3;
    }
    if (i + 1 < n && src[i] == '<' && src[i + 1] == '<') {
        size_t j = i + 2;
        bool strip = (j < n && src[j] == '-');
        if (strip) j++;
        while (j < n && (src[j] == ' ' || src[j] == '\t')) j++;
        Buf delim;
        buf_init(&delim);
        for (; j < n && !strchr(" \t\r\n;&|<>()", src[j]); j++) {
            if (!strchr("'\"\\", src[j])) buf_push_c(&delim, src[j]);
        }
        if (delim.len == 0) {
            guard_sv_push(&cx->out->unknowns, "heredoc without delimiter");
            buf_free(&delim);
        } else {
            if (cx->n_ph >= cx->cap_ph) {
                cx->ph = (PendingHeredoc *)guard_vec_grow(cx->ph, &cx->cap_ph, sizeof(*cx->ph), 4);
            }
            cx->ph[cx->n_ph++] = (PendingHeredoc){ buf_take(&delim, NULL), strip, SIZE_MAX };
        }
        return j;
    }
    size_t j = i + 1;
    if (j < n && strchr(">&|", src[j])) j++;
    if (src[j - 1] == '&' && j < n && (isdigit((unsigned char)src[j]) || src[j] == '-')) {
        while (j < n && (isdigit((unsigned char)src[j]) || src[j] == '-')) j++;
        return j;
    }
    cx->next_redir = true;
    return j;
}

void guard_lex_script(const char *src, LexResult *out) {
    memset(out, 0, sizeof(*out));
    LexCtx cx = { .out = out };
    buf_init(&cx.word);
    size_t n = strlen(src), i = 0;

    while (i < n) {
        char c = src[i];
        size_t e = 0;
        if (c == '\n') {
            lex_end_cmd(&cx, false);
            i = lex_read_heredocs(&cx, src, i + 1, n);
        } else if (c == ' ' || c == '\t' || c == '\r') {
            lex_push_word(&cx);
            i++;
        } else if (c == '#' && !cx.has_word) {
            const char *nl = (const char *)memchr(src + i, '\n', n - i);
            i = nl ? (size_t)(nl - src) : n;
        } else if (c == '\\') {
            if (i + 1 < n && src[i + 1] == '\n') i += 2;
            else {
                cx.has_word = true;
                if (i + 1 < n) { buf_push_c(&cx.word, src[i + 1]); i += 2; }
                else i = n;
            }
        } else if (c == '\'') {
            cx.has_word = true;
            const char *p = (const char *)memchr(src + i + 1, '\'', n - i - 1);
            e = p ? (size_t)(p - src) : n;
            if (!p) guard_sv_push(&out->unknowns, "unbalanced single quote");
            buf_push(&cx.word, src + i + 1, e - (i + 1));
            i = p ? e + 1 : n;
        } else if (c == '"') {
            cx.has_word = true;
            if (match_delim(src, i + 1, n, true, &e)) {
                unquote_double(src + i + 1, e - (i + 1), &cx.word, &out->inner);
                i = e + 1;
            } else {
                guard_sv_push(&out->unknowns, "unbalanced double quote");
                buf_push(&cx.word, src + i + 1, n - i - 1);
                i = n;
            }
        } else if (c == '`') {
            if (lex_backtick(src, i, n, &cx.word, &out->inner, &e)) { cx.has_word = true; i = e; }
            else { guard_sv_push(&out->unknowns, "unbalanced backtick"); i = n; }
        } else if (c == '$') {
            i = lex_dollar(&cx, src, i, n);
        } else if ((c == '<' || c == '>') && i + 1 < n && src[i + 1] == '(' && !cx.has_word) {
            i = lex_paren_subst(&cx, src, i + 2, n, "unbalanced process substitution", true);
        } else if (c == '(' && !cx.has_word) {
            i = (i + 1 < n && src[i + 1] == ')')
              ? i + 2
              : lex_paren_subst(&cx, src, i + 1, n, "unbalanced ( )", false);
        } else if (c == ')') {
            lex_push_word(&cx);
            i++;
        } else if (c == ';' || c == '&' || c == '|') {
            if (c == '&' && i + 1 < n && src[i + 1] == '>') {
                lex_push_word(&cx);
                cx.next_redir = true;
                i += (i + 2 < n && src[i + 2] == '>') ? 3 : 2;
            } else if (i + 1 < n && src[i + 1] == c) {
                lex_end_cmd(&cx, false);
                i += 2;
            } else if (c == '|' && i + 1 < n && src[i + 1] == '&') {
                lex_end_cmd(&cx, true);
                i += 2;
            } else {
                lex_end_cmd(&cx, c == '|');
                i++;
            }
        } else if (c == '<' || c == '>') {
            i = lex_redir(&cx, src, i, n);
        } else {
            cx.has_word = true;
            buf_push_c(&cx.word, c);
            i++;
        }
    }

    lex_end_cmd(&cx, false);
    for (size_t k = 0; k < cx.n_ph; k++) {
        char msg[128];
        snprintf(msg, sizeof(msg), "heredoc %.64s has no body", cx.ph[k].delim);
        guard_sv_push(&out->unknowns, msg);
        if (cx.ph[k].cmd_idx < out->n_cmds) guard_sv_push(&out->cmds[cx.ph[k].cmd_idx].heredocs, "");
        free(cx.ph[k].delim);
    }
    free(cx.ph);
    buf_free(&cx.word);
}

char *guard_join_words_replace_dyn(char *const *words, size_t n, const char *dyn_repl) {
    Buf b;
    buf_init(&b);
    size_t mlen = strlen(GUARD_DYN_MARK);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) buf_push_c(&b, ' ');
        for (const char *s = words[i]; *s;) {
            if (dyn_repl && strncmp(s, GUARD_DYN_MARK, mlen) == 0) {
                buf_puts(&b, dyn_repl);
                s += mlen;
            } else {
                buf_push_c(&b, *s++);
            }
        }
    }
    return buf_take(&b, NULL);
}
