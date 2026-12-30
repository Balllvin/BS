#include "bs_agent.h"

typedef struct { char *delim; bool strip; size_t cmd_idx; } PendingHeredoc;
typedef struct {
    LexResult *out; LexCmd cmd; Buf word;
    bool has_word, next_redir, next_herestr;
    PendingHeredoc *ph; size_t n_ph, cap_ph;
} LexCtx;

void *guard_vec_grow(void *p, size_t *cap, size_t elem_sz, size_t init_cap) {
    size_t ncap = *cap ? (*cap * 2) : init_cap;
    void *np = realloc(p, ncap * elem_sz); if (!np) abort();
    *cap = ncap; return np;
}

void guard_sv_push_n(StrVec *v, const char *s, size_t len) {
    if (v->len >= v->cap) v->items = (char **)guard_vec_grow(v->items, &v->cap, sizeof(char *), 8);
    char *copy = (char *)malloc(len + 1); if (!copy) abort();
    if (len > 0) memcpy(copy, s, len);
    copy[len] = '\0'; v->items[v->len++] = copy;
}

void guard_sv_push(StrVec *v, const char *s) { guard_sv_push_n(v, s, strlen(s)); }

void guard_sv_free(StrVec *v) { str_list_free(v->items, v->len); memset(v, 0, sizeof(*v)); }

void guard_lex_result_free(LexResult *r) {
    for (size_t i = 0; i < r->n_cmds; i++) {
        guard_sv_free(&r->cmds[i].words); guard_sv_free(&r->cmds[i].redirects);
        guard_sv_free(&r->cmds[i].heredocs); guard_sv_free(&r->cmds[i].herestrings);
    }
    free(r->cmds); guard_sv_free(&r->inner); guard_sv_free(&r->unknowns);
}

static bool match_backtick(const char *s, size_t j, size_t n, size_t *out_end) {
    for (; j < n; j++) { if (s[j] == '\\') j++; else if (s[j] == '`') { *out_end = j; return true; } }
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
        } else if (!dq && c == '"') { if (!match_delim(s, j + 1, n, true, &end)) return false; j = end + 1; }
        else if (c == '`') { if (!match_backtick(s, j + 1, n, &end)) return false; j = end + 1; }
        else if (dq && c == '$' && j + 1 < n && s[j + 1] == '(') { if (!match_delim(s, j + 2, n, false, &end)) return false; j = end; }
        else if (!dq && c == '(') { depth++; j++; }
        else if (!dq && c == ')' && --depth == 0) { *out_end = j + 1; return true; }
        else j++;
    }
    return false;
}

static size_t scan_var_tok(const char *s, size_t j, size_t n, Buf *out, StrVec *unk) {
    buf_puts(out, GUARD_DYN_MARK);
    if (s[j] == '{') {
        const char *p = (const char *)memchr(s + j, '}', n - j);
        if (!p && unk) { guard_sv_push(unk, "unbalanced ${ }"); return n; }
        return p ? (size_t)(p - s) + 1 : n;
    }
    if (!isalpha((unsigned char)s[j]) && s[j] != '_') return j + 1;
    while (j < n && (isalnum((unsigned char)s[j]) || s[j] == '_')) j++;
    return j;
}

static bool lex_backtick(const char *s, size_t i, size_t n, Buf *out, StrVec *inner, size_t *next_i) {
    size_t e = 0;
    if (!match_backtick(s, i + 1, n, &e)) return false;
    Buf b; buf_init(&b);
    for (size_t k = i + 1; k < e; k++) buf_push_c(&b, (s[k] == '\\' && k + 1 < e && s[k + 1] == '`') ? s[++k] : s[k]);
    guard_sv_push_n(inner, b.data ? b.data : "", b.len);
    buf_free(&b); buf_puts(out, GUARD_DYN_MARK); *next_i = e + 1; return true;
}

static void unquote_double(const char *s, size_t n, Buf *out, StrVec *inner) {
    for (size_t i = 0; i < n;) {
        char c = s[i]; size_t end = 0;
        if (c == '\\') { if (i + 1 < n && strchr("$`\"\\\n", s[i + 1])) { buf_push_c(out, s[i + 1]); i += 2; } else { buf_push_c(out, '\\'); i++; } }
        else if (c == '$' && i + 1 < n && s[i + 1] == '(' && !(i + 2 < n && s[i + 2] == '(')) {
            if (match_delim(s, i + 2, n, false, &end)) { guard_sv_push_n(inner, s + i + 2, end - 1 - (i + 2)); i = end; }
            else {
                size_t depth = 1, j = i + 2;
                while (j < n && depth > 0) { depth += (s[j] == '(') - (s[j] == ')'); j++; }
                guard_sv_push_n(inner, s + i + 2, (j > i + 2 ? j - 1 : i + 2) - (i + 2)); i = j;
            }
            buf_puts(out, GUARD_DYN_MARK);
        } else if (c == '`' && lex_backtick(s, i, n, out, inner, &end)) { i = end; }
        else if (c == '$' && i + 1 < n && (isalnum((unsigned char)s[i + 1]) || strchr("_{@*#?", s[i + 1]))) i = scan_var_tok(s, i + 1, n, out, NULL);
        else { buf_push_c(out, c); i++; }
    }
}

static void lex_push_word(LexCtx *cx) {
    if (!cx->has_word) return;
    StrVec *dst = cx->next_redir ? &cx->cmd.redirects : cx->next_herestr ? &cx->cmd.herestrings : &cx->cmd.words;
    guard_sv_push_n(dst, cx->word.data ? cx->word.data : "", cx->word.len);
    cx->next_redir = cx->next_herestr = cx->has_word = false; buf_clear(&cx->word);
}

static void lex_end_cmd(LexCtx *cx, bool pipe_out) {
    lex_push_word(cx);
    if (cx->cmd.words.len || cx->cmd.redirects.len || cx->cmd.heredocs.len) {
        if (cx->out->n_cmds >= cx->out->cap_cmds) cx->out->cmds = (LexCmd *)guard_vec_grow(cx->out->cmds, &cx->out->cap_cmds, sizeof(LexCmd), 8);
        size_t idx = cx->out->n_cmds;
        cx->out->cmds[cx->out->n_cmds++] = cx->cmd;
        for (size_t k = 0; k < cx->n_ph; k++) if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = idx;
    } else {
        guard_sv_free(&cx->cmd.words); guard_sv_free(&cx->cmd.redirects);
        guard_sv_free(&cx->cmd.heredocs); guard_sv_free(&cx->cmd.herestrings);
        for (size_t k = 0; k < cx->n_ph; k++) if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = SIZE_MAX - 1;
    }
    memset(&cx->cmd, 0, sizeof(cx->cmd)); cx->cmd.piped_into = pipe_out;
}

static size_t lex_read_heredocs(LexCtx *cx, const char *src, size_t i, size_t n) {
    for (size_t k = 0; k < cx->n_ph; k++) {
        Buf body; buf_init(&body); bool found = false; size_t dlen = strlen(cx->ph[k].delim);
        while (i < n) {
            const char *nl = (const char *)memchr(src + i, '\n', n - i);
            size_t e = nl ? (size_t)(nl - src) : n, llen = e - i, clen = llen;
            const char *line = src + i, *cmp = line; i = (e < n) ? e + 1 : n;
            if (cx->ph[k].strip) while (clen > 0 && *cmp == '\t') { cmp++; clen--; }
            if (clen == dlen && !memcmp(cmp, cx->ph[k].delim, dlen)) { found = true; break; }
            if (body.len > 0) buf_push_c(&body, '\n');
            buf_push(&body, line, llen);
        }
        if (!found) { char msg[128]; snprintf(msg, sizeof(msg), "heredoc %.64s is not closed", cx->ph[k].delim); guard_sv_push(&cx->out->unknowns, msg); }
        if (cx->ph[k].cmd_idx < cx->out->n_cmds) guard_sv_push_n(&cx->out->cmds[cx->ph[k].cmd_idx].heredocs, body.data ? body.data : "", body.len);
        buf_free(&body); free(cx->ph[k].delim);
    }
    cx->n_ph = 0; return i;
}

static size_t lex_paren_subst(LexCtx *cx, const char *src, size_t start, size_t n, const char *err, bool dyn) {
    size_t e = 0;
    if (!match_delim(src, start, n, false, &e)) { guard_sv_push(&cx->out->unknowns, err); return n; }
    guard_sv_push_n(&cx->out->inner, src + start, e - 1 - start);
    if (dyn) { cx->has_word = true; buf_puts(&cx->word, GUARD_DYN_MARK); }
    return e;
}

static size_t lex_dollar(LexCtx *cx, const char *src, size_t i, size_t n) {
    if (i + 2 < n && src[i + 1] == '(' && src[i + 2] == '(') {
        size_t e = 0;
        if (!match_delim(src, i + 2, n, false, &e)) { guard_sv_push(&cx->out->unknowns, "unbalanced $(( ))"); return n; }
        size_t end_in = (e < n && src[e] == ')') ? (e - 1) : (e >= 2 ? e - 2 : e);
        if (end_in > i + 3) {
            char *tmp = (char *)malloc(end_in - (i + 3) + 1);
            if (tmp) {
                memcpy(tmp, src + i + 3, end_in - (i + 3)); tmp[end_in - (i + 3)] = '\0';
                LexResult sub; guard_lex_script(tmp, &sub);
                for (size_t k = 0; k < sub.inner.len; k++) guard_sv_push(&cx->out->inner, sub.inner.items[k]);
                for (size_t k = 0; k < sub.unknowns.len; k++) guard_sv_push(&cx->out->unknowns, sub.unknowns.items[k]);
                guard_lex_result_free(&sub); free(tmp);
            }
        }
        cx->has_word = true; buf_push_c(&cx->word, '0');
        return (e < n && src[e] == ')') ? e + 1 : e;
    }
    if (i + 1 < n && src[i + 1] == '(') return lex_paren_subst(cx, src, i + 2, n, "unbalanced $( )", true);
    if (i + 1 < n && src[i + 1] == '\'') {
        size_t j = i + 2;
        for (cx->has_word = true; j < n && src[j] != '\'';) { if (src[j] == '\\' && j + 1 < n) { buf_push_c(&cx->word, src[j + 1]); j += 2; } else buf_push_c(&cx->word, src[j++]); }
        if (j < n) return j + 1;
        guard_sv_push(&cx->out->unknowns, "unbalanced $'"); return n;
    }
    if (i + 1 < n && (isalnum((unsigned char)src[i + 1]) || strchr("_{@*#?$!-", src[i + 1]))) { cx->has_word = true; return scan_var_tok(src, i + 1, n, &cx->word, &cx->out->unknowns); }
    cx->has_word = true; buf_push_c(&cx->word, '$'); return i + 1;
}

static size_t lex_redir(LexCtx *cx, const char *src, size_t i, size_t n) {
    bool num = cx->has_word && cx->word.len > 0;
    for (size_t k = 0; num && k < cx->word.len; k++) num = isdigit((unsigned char)cx->word.data[k]);
    if (cx->has_word && !num) lex_push_word(cx); else { buf_clear(&cx->word); cx->has_word = false; }
    if (i + 2 < n && src[i] == '<' && src[i + 1] == '<' && src[i + 2] == '<') { cx->next_herestr = true; return i + 3; }
    if (i + 1 < n && src[i] == '<' && src[i + 1] == '<') {
        size_t j = i + 2; bool strip = (j < n && src[j] == '-'); if (strip) j++;
        while (j < n && (src[j] == ' ' || src[j] == '\t')) j++;
        Buf delim; buf_init(&delim);
        for (; j < n && !strchr(" \t\r\n;&|<>()", src[j]); j++) if (!strchr("'\"\\", src[j])) buf_push_c(&delim, src[j]);
        if (delim.len == 0) { guard_sv_push(&cx->out->unknowns, "heredoc without delimiter"); buf_free(&delim); }
        else {
            if (cx->n_ph >= cx->cap_ph) cx->ph = (PendingHeredoc *)guard_vec_grow(cx->ph, &cx->cap_ph, sizeof(*cx->ph), 4);
            cx->ph[cx->n_ph++] = (PendingHeredoc){ buf_take(&delim, NULL), strip, SIZE_MAX };
        }
        return j;
    }
    size_t j = i + 1; if (j < n && strchr(">&|", src[j])) j++;
    if (src[j - 1] == '&' && j < n && (isdigit((unsigned char)src[j]) || src[j] == '-')) {
        while (j < n && (isdigit((unsigned char)src[j]) || src[j] == '-')) j++;
        return j;
    }
    cx->next_redir = true; return j;
}

void guard_lex_script(const char *src, LexResult *out) {
    memset(out, 0, sizeof(*out));
    LexCtx cx = { .out = out }; buf_init(&cx.word);
    size_t n = strlen(src), i = 0;
    while (i < n) {
        char c = src[i]; size_t e = 0;
        if (c == '\n') { lex_end_cmd(&cx, false); i = lex_read_heredocs(&cx, src, i + 1, n); }
        else if (c == ' ' || c == '\t' || c == '\r') { lex_push_word(&cx); i++; }
        else if (c == '#' && !cx.has_word) { const char *nl = (const char *)memchr(src + i, '\n', n - i); i = nl ? (size_t)(nl - src) : n; }
        else if (c == '\\') {
            if (i + 1 < n && src[i + 1] == '\n') i += 2;
            else { cx.has_word = true; if (i + 1 < n) { buf_push_c(&cx.word, src[i + 1]); i += 2; } else i = n; }
        } else if (c == '\'') {
            cx.has_word = true; const char *p = (const char *)memchr(src + i + 1, '\'', n - i - 1);
            e = p ? (size_t)(p - src) : n; if (!p) guard_sv_push(&out->unknowns, "unbalanced single quote");
            buf_push(&cx.word, src + i + 1, e - (i + 1)); i = p ? e + 1 : n;
        } else if (c == '"') {
            cx.has_word = true;
            if (match_delim(src, i + 1, n, true, &e)) { unquote_double(src + i + 1, e - (i + 1), &cx.word, &out->inner); i = e + 1; }
            else { guard_sv_push(&out->unknowns, "unbalanced double quote"); buf_push(&cx.word, src + i + 1, n - i - 1); i = n; }
        } else if (c == '`') {
            if (lex_backtick(src, i, n, &cx.word, &out->inner, &e)) { cx.has_word = true; i = e; }
            else { guard_sv_push(&out->unknowns, "unbalanced backtick"); i = n; }
        } else if (c == '$') i = lex_dollar(&cx, src, i, n);
        else if ((c == '<' || c == '>') && i + 1 < n && src[i + 1] == '(' && !cx.has_word) i = lex_paren_subst(&cx, src, i + 2, n, "unbalanced process substitution", true);
        else if (c == '(' && !cx.has_word) i = (i + 1 < n && src[i + 1] == ')') ? i + 2 : lex_paren_subst(&cx, src, i + 1, n, "unbalanced ( )", false);
        else if (c == ')') { lex_push_word(&cx); i++; }
        else if (c == ';' || c == '&' || c == '|') {
            if (c == '&' && i + 1 < n && src[i + 1] == '>') { lex_push_word(&cx); cx.next_redir = true; i += (i + 2 < n && src[i + 2] == '>') ? 3 : 2; }
            else if (i + 1 < n && src[i + 1] == c) { lex_end_cmd(&cx, false); i += 2; }
            else if (c == '|' && i + 1 < n && src[i + 1] == '&') { lex_end_cmd(&cx, true); i += 2; }
            else { lex_end_cmd(&cx, c == '|'); i++; }
        } else if (c == '<' || c == '>') i = lex_redir(&cx, src, i, n);
        else { cx.has_word = true; buf_push_c(&cx.word, c); i++; }
    }
    lex_end_cmd(&cx, false);
    for (size_t k = 0; k < cx.n_ph; k++) {
        char msg[128]; snprintf(msg, sizeof(msg), "heredoc %.64s has no body", cx.ph[k].delim);
        guard_sv_push(&out->unknowns, msg);
        if (cx.ph[k].cmd_idx < out->n_cmds) guard_sv_push(&out->cmds[cx.ph[k].cmd_idx].heredocs, "");
        free(cx.ph[k].delim);
    }
    free(cx.ph); buf_free(&cx.word);
}

char *guard_join_words_replace_dyn(char *const *words, size_t n, const char *dyn_repl) {
    Buf b; buf_init(&b); size_t mlen = strlen(GUARD_DYN_MARK);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) buf_push_c(&b, ' ');
        for (const char *s = words[i]; *s;) {
            if (dyn_repl && !strncmp(s, GUARD_DYN_MARK, mlen)) { buf_puts(&b, dyn_repl); s += mlen; } else buf_push_c(&b, *s++);
        }
    }
    return buf_take(&b, NULL);
}

const char *guard_path_base(const char *w) { const char *sl = strrchr(w, '/'); return sl ? sl + 1 : w; }
bool guard_has_dyn(const char *s) { return s && strstr(s, GUARD_DYN_MARK) != NULL; }
bool guard_is_ident_start(char c) { return isalpha((unsigned char)c) || c == '_'; }
bool guard_is_word_ch(char c) { return isalnum((unsigned char)c) || c == '_'; }
bool guard_in_strv(const char *s, const char *const *v) { for (; v && *v; v++) if (!strcmp(s, *v)) return true; return false; }

bool guard_in_words(const char *s, const char *words) {
    if (!s || !s[0] || !words || strchr(s, ' ')) return false;
    size_t len = strlen(s);
    for (const char *p = words; *p;) {
        const char *sp = strchr(p, ' '); size_t wlen = sp ? (size_t)(sp - p) : strlen(p);
        if (wlen == len && !memcmp(p, s, len)) return true;
        if (!sp) break;
        p = sp + 1;
    }
    return false;
}

const char *guard_first_arg_words(char *const *args, size_t n, const char *words) {
    for (size_t i = 0; i < n; i++) if (guard_in_words(args[i], words)) return args[i];
    return NULL;
}
bool guard_any_arg_prefix(char *const *args, size_t n, const char *pfx) {
    size_t plen = strlen(pfx);
    for (size_t i = 0; i < n; i++) if (!strncmp(args[i], pfx, plen)) return true;
    return false;
}
bool guard_has_short_flag(char *const *args, size_t n, char ch) {
    for (size_t i = 0; i < n; i++) if (args[i][0] == '-' && isalpha((unsigned char)args[i][1]) && strchr(args[i] + 1, ch)) return true;
    return false;
}

bool guard_is_assign(const char *s, bool shell_ok) {
    if (!guard_is_ident_start(s[0])) return false;
    size_t i = 1; while (guard_is_word_ch(s[i])) i++;
    if (shell_ok && s[i] == '[') { const char *rb = strchr(s + i + 1, ']'); if (!rb) return false; i = (size_t)(rb - s) + 1; }
    if (shell_ok && s[i] == '+') i++;
    return s[i] == '=';
}

bool guard_is_valued_eq_opt(const char *s) {
    if (s[0] != '-') return false;
    size_t i = (s[1] == '-') ? 2 : 1;
    if (!isalpha((unsigned char)s[i])) return false;
    while (guard_is_word_ch(s[i]) || s[i] == '-') i++;
    return s[i] == '=';
}

bool guard_is_alpha_c_opt(const char *s, bool last_only) {
    size_t len = strlen(s);
    if (len < 2 || s[0] != '-' || s[1] == '-' || (last_only && s[len - 1] != 'c')) return false;
    bool has_c = false;
    for (size_t i = 1; s[i]; i++) { if (!isalpha((unsigned char)s[i])) return false; if (s[i] == 'c') has_c = true; }
    return has_c;
}

bool guard_is_mkfs_cmd(const char *s) {
    if (!strcmp(s, "mkfs")) return true;
    if (strncmp(s, "mkfs.", 5) != 0 || !s[5]) return false;
    for (size_t i = 5; s[i]; i++) if (!guard_is_word_ch(s[i])) return false;
    return true;
}

bool guard_is_rsync_remote(const char *s) {
    if (!strncmp(s, "rsync://", 8)) return true;
    if (!s[0] || strchr("/.~-", s[0])) return false;
    for (size_t i = 1; s[i]; i++) { if (s[i] == '/') return false; if (s[i] == ':') return true; }
    return false;
}

static bool lower_copy(char *dst, size_t cap, const char *src, size_t len) {
    if (len >= cap) return false;
    for (size_t i = 0; i < len; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[len] = '\0'; return true;
}

static bool tool_name_matches(const char *rule_name_lower, const char *tool_lower) {
    static const struct { const char *canon, *aliases; } tbl[] = {
        { "bash", "bash shell run_command exec" }, { "read", "read read_file view cat" },
        { "write", "write write_file create create_file" },
        { "edit", "edit apply_patch str_replace multi_edit edit_file multiedit patch" },
        { "webfetch", "web_fetch fetch webfetch" }, { "websearch", "web_search websearch" },
        { "grep", "grep search" }, { "glob", "glob find_files ls list" },
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) if (!strcmp(rule_name_lower, tbl[i].canon)) return guard_in_words(tool_lower, tbl[i].aliases);
    return !strcmp(rule_name_lower, tool_lower);
}

static bool shell_spec_matches(const char *spec, const char *c) {
    size_t slen = strlen(spec);
    if (slen >= 2 && !strcmp(spec + slen - 2, ":*")) {
        size_t plen = slen - 2;
        return (strlen(c) == plen && !strncmp(c, spec, plen)) || (!strncmp(c, spec, plen) && c[plen] == ' ');
    }
    return strchr(spec, '*') ? glob_match(spec, c) : !strcmp(c, spec);
}

static void collect_all_commands(const char *cmd, int depth, StrVec *cmds) {
    LexResult lx; guard_lex_script(cmd, &lx);
    for (size_t i = 0; i < lx.n_cmds; i++) {
        char *joined = guard_join_words_replace_dyn(lx.cmds[i].words.items, lx.cmds[i].words.len, NULL);
        guard_sv_push(cmds, joined); free(joined);
    }
    if (depth < 8) for (size_t i = 0; i < lx.inner.len; i++) collect_all_commands(lx.inner.items[i], depth + 1, cmds);
    guard_lex_result_free(&lx);
}

static void resolve_against_cwd(const char *cwd, const char *p, char *out, size_t cap) {
    size_t i = 0; while (isalpha((unsigned char)p[i])) i++;
    if (i > 0 && !strncmp(p + i, "://", 3)) { snprintf(out, cap, "%s", p); return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char joined[PATH_MAX * 2]; snprintf(joined, sizeof(joined), "%s/%s", (cwd && cwd[0]) ? cwd : "/", p);
    normalize_lexical_path(joined, out, cap);
}

static bool path_spec_matches(const char *spec, const char *arg, const char *cwd) {
    if ((!arg || !arg[0]) && spec[0]) return false;
    char abs_arg[PATH_MAX], pat[PATH_MAX];
    resolve_against_cwd(cwd, arg ? arg : "", abs_arg, sizeof(abs_arg));
    resolve_against_cwd(cwd, !strncmp(spec, "./", 2) ? spec + 2 : spec, pat, sizeof(pat));
    if (glob_match(pat, abs_arg) || !strcmp(abs_arg, pat)) return true;
    size_t plen = strlen(pat), dlen = (plen >= 3 && !strcmp(pat + plen - 3, "/**")) ? plen - 3 : plen;
    return dlen > 0 && !strncmp(abs_arg, pat, dlen) && abs_arg[dlen] == '/';
}

static bool matches_tool_rule_impl(const char *rule, const char *tool, const char *arg,
                                   const char *cwd, bool recurse_shell) {
    if (!rule || !tool) return false;
    while (isspace((unsigned char)*rule)) rule++;
    if (!guard_is_ident_start(*rule)) return false;
    const char *p = rule; while (guard_is_word_ch(*p) || *p == '-') p++;
    char rule_name[128], tool_lower[128];
    if (!lower_copy(rule_name, sizeof(rule_name), rule, (size_t)(p - rule)) ||
        !lower_copy(tool_lower, sizeof(tool_lower), tool, strlen(tool)) ||
        !tool_name_matches(rule_name, tool_lower)) return false;
    while (isspace((unsigned char)*p)) p++;
    if (*p == '\0') return true;
    if (*p++ != '(') return false;
    const char *end = rule + strlen(rule);
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (end <= p || end[-1] != ')') return false;
    for (end--; p < end && isspace((unsigned char)*p); p++) {}
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (p == end || (end - p == 1 && *p == '*')) return true;

    size_t slen = (size_t)(end - p); char *spec = (char *)malloc(slen + 1);
    if (!spec) abort();
    memcpy(spec, p, slen); spec[slen] = '\0';
    bool ok = false;
    if (!strcmp(rule_name, "bash")) {
        char *cmd = bs_strdup(arg ? arg : ""); trim_ascii(cmd);
        if (!(ok = shell_spec_matches(spec, cmd)) && recurse_shell) {
            StrVec cmds = { 0 }; collect_all_commands(cmd, 0, &cmds);
            for (size_t i = 0; i < cmds.len && !ok; i++) ok = shell_spec_matches(spec, cmds.items[i]);
            guard_sv_free(&cmds);
        }
        free(cmd);
    } else ok = path_spec_matches(spec, arg, cwd);
    free(spec); return ok;
}

bool matches_tool_rule(const char *rule, const char *tool, const char *arg, const char *cwd) { return matches_tool_rule_impl(rule, tool, arg, cwd, true); }
bool match_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd) {
    for (size_t i = 0; rules && i < n_rules; i++) if (rules[i] && matches_tool_rule(rules[i], tool, arg, cwd)) return true;
    return false;
}

bool match_allow_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd) {
    if (!rules || n_rules == 0 || !tool) return false;
    char tl[128]; if (!lower_copy(tl, sizeof(tl), tool, strlen(tool))) return false;
    if (!tool_name_matches("bash", tl)) return match_rule_list(rules, n_rules, tool, arg, cwd);
    char *cmd = bs_strdup(arg ? arg : ""); trim_ascii(cmd);
    StrVec cmds = { 0 }; collect_all_commands(cmd, 0, &cmds); free(cmd);
    if (cmds.len == 0) { guard_sv_free(&cmds); return match_rule_list(rules, n_rules, tool, arg, cwd); }
    bool all_ok = true;
    for (size_t i = 0; i < cmds.len && all_ok; i++) {
        bool one_ok = false;
        for (size_t r = 0; r < n_rules && !one_ok; r++) if (rules[r] && matches_tool_rule_impl(rules[r], tool, cmds.items[i], cwd, false)) one_ok = true;
        if (!one_ok) all_ok = false;
    }
    guard_sv_free(&cmds); return all_ok;
}

static bool has_tok(const char *hay, const char *tok, bool ci, bool swb, bool ewb) {
    size_t tlen = strlen(tok), hlen = strlen(hay);
    if (!tlen || hlen < tlen) return false;
    for (size_t i = 0; i + tlen <= hlen; i++) {
        bool eq = ci ? !strncasecmp(hay + i, tok, tlen) : !memcmp(hay + i, tok, tlen);
        if (eq && !(swb && i > 0 && guard_is_word_ch(hay[i - 1])) && !(ewb && i + tlen < hlen && guard_is_word_ch(hay[i + tlen]))) return true;
    }
    return false;
}

static bool has_any_tok(const char *hay, const char *const *toks, bool ci, bool swb, bool ewb) {
    for (size_t i = 0; toks[i]; i++) if (has_tok(hay, toks[i], ci, swb, ewb)) return true;
    return false;
}

bool guard_code_has_delete(const char *s) {
    static const char *const DEL[] = { "rmtree", "os.remove", "os.unlink", "os.rmdir", "removedirs", "unlinkSync", "rmSync", "rmdirSync",
        "fs.rm", "fs.unlink", "promises.rm", "rimraf", "FileUtils.rm", "File.delete", "Remove-Item", "shutil.move", NULL };
    return has_any_tok(s, DEL, false, true, true) || has_tok(s, ".unlink(", false, false, false) || has_tok(s, "truncate(", false, true, false);
}

bool guard_code_has_spawn(const char *s) {
    static const char *const SPN[] = { "os.system", "subprocess", "popen", "Popen", "child_process", "execSync", "spawnSync", "Bun.spawn",
        "Deno.Command", "IO.popen", "Open3", "shell_exec", "passthru", "proc_open", "do shell script", "Start-Process", "Invoke-Expression", NULL };
    static const char *const CALLS[] = { "exec(", "spawn(", "system(", NULL };
    if (has_any_tok(s, SPN, false, true, true) || has_any_tok(s, CALLS, false, true, false)) return true;
    const char *bt1 = strchr(s, '`'); return bt1 && strchr(bt1 + 1, '`') != NULL;
}

bool guard_code_has_net(const char *s) {
    static const char *const NET[] = { "urllib", "requests.", "http.client", "httpx", "aiohttp", "socket.", "fetch(", "http.get", "http.request",
        "https.get", "https.request", "net.connect", "XMLHttpRequest", "Net::HTTP", "open-uri", "LWP::",
        "IO::Socket", "curl_", "Invoke-WebRequest", "Invoke-RestMethod", "websocket", NULL };
    if (has_any_tok(s, NET, true, true, false)) return true;
    const char *fgc = strstr(s, "file_get_contents(");
    return fgc && (has_tok(fgc, "http://", true, false, false) || has_tok(fgc, "https://", true, false, false));
}

bool guard_has_fork_bomb(const char *src) {
    size_t n = strlen(src);
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '\'' || src[i] == '"') { for (char q = src[i++]; i < n && src[i] != q; i++) if (src[i] == '\\' && q == '"') i++; continue; }
        if (src[i] != '(' || i + 1 >= n || src[i + 1] != ')' || i == 0) continue;
        size_t s = i, j = i + 2;
        while (s > 0 && (guard_is_word_ch(src[s - 1]) || src[s - 1] == ':' || src[s - 1] == '.')) s--;
        size_t flen = i - s, k = 0, depth = 1, hits = 0;
        while (flen > 0 && j < n && (src[j] == ' ' || src[j] == '\t')) j++;
        if (flen == 0 || j >= n || src[j] != '{') continue;
        for (k = j + 1; k < n && depth > 0; k++) depth += (src[k] == '{') - (src[k] == '}');
        bool has_pipe_bg = false;
        for (size_t p = j + 1; p + flen <= k; p++) { if (src[p] == '|' || src[p] == '&') has_pipe_bg = true; if (!memcmp(src + p, src + s, flen)) hits++; }
        if (hits >= 2 && has_pipe_bg) return true;
    }
    return false;
}
