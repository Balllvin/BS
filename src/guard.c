#include "bs.h"

#define GUARD_MAX_DEPTH 12
#define GUARD_DYN_MARK "\x01dyn\x01"

/* ---------- Dynamic String Vector, Lexer Types & Flags ---------- */

typedef struct { char **items; size_t len, cap; } StrVec;
typedef struct { StrVec words, redirects, heredocs, herestrings; bool piped_into; } LexCmd;
typedef struct { char *delim; bool strip; size_t cmd_idx; } PendingHeredoc;
typedef struct { LexCmd *cmds; size_t n_cmds, cap_cmds; StrVec inner, unknowns; } LexResult;
typedef struct {
    LexResult *out; LexCmd cmd; Buf word; bool has_word, next_redir, next_herestr;
    PendingHeredoc *ph; size_t n_ph, cap_ph;
} LexCtx;
typedef struct { ShellAnalysis *out; int reason_prio; } AnalysisState;

static void *vec_grow(void *p, size_t *cap, size_t elem_sz, size_t init_cap) {
    size_t ncap = *cap ? (*cap * 2) : init_cap;
    void *np = realloc(p, ncap * elem_sz);
    if (!np) abort();
    *cap = ncap;
    return np;
}

static void sv_push_n(StrVec *v, const char *s, size_t len) {
    if (v->len >= v->cap) v->items = (char **)vec_grow(v->items, &v->cap, sizeof(char *), 8);
    char *copy = (char *)malloc(len + 1);
    if (!copy) abort();
    if (len > 0) memcpy(copy, s, len);
    copy[len] = '\0';
    v->items[v->len++] = copy;
}

static void sv_push(StrVec *v, const char *s) { sv_push_n(v, s, strlen(s)); }

static void sv_free(StrVec *v) {
    for (size_t i = 0; i < v->len; i++) free(v->items[i]);
    free(v->items);
    memset(v, 0, sizeof(*v));
}

static void lex_cmd_free(LexCmd *c) {
    sv_free(&c->words); sv_free(&c->redirects); sv_free(&c->heredocs); sv_free(&c->herestrings);
}

static void lex_result_free(LexResult *r) {
    for (size_t i = 0; i < r->n_cmds; i++) lex_cmd_free(&r->cmds[i]);
    free(r->cmds); sv_free(&r->inner); sv_free(&r->unknowns);
}

static void flag_set(AnalysisState *st, int prio, int mask, const char *fmt, ...) {
    if (mask & 1) st->out->is_destructive = true;
    if (mask & 2) st->out->needs_approval = true;
    if (mask & 4) st->out->needs_network = true;
    if (prio <= st->reason_prio) return;
    st->reason_prio = prio;
    va_list ap; va_start(ap, fmt);
    vsnprintf(st->out->reason, sizeof(st->out->reason), fmt, ap);
    va_end(ap);
}

#define flag_destructive(st, ...) flag_set((st), 4, 3, __VA_ARGS__)
#define flag_approval(st, p, ...) flag_set((st), (p), 2, __VA_ARGS__)
#define flag_network(st, ...)     flag_set((st), 1, 4, __VA_ARGS__)

/* ---------- POSIX Shell Lexer ---------- */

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
        } else if (!dq && c == '(') { depth++; j++; }
        else if (!dq && c == ')' && --depth == 0) { *out_end = j + 1; return true; }
        else j++;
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
    Buf b; buf_init(&b);
    for (size_t k = i + 1; k < e; k++) {
        if (s[k] == '\\' && k + 1 < e && s[k + 1] == '`') buf_push_c(&b, s[++k]);
        else buf_push_c(&b, s[k]);
    }
    sv_push_n(inner, b.data ? b.data : "", b.len); buf_free(&b);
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
            if (match_delim(s, i + 2, n, false, &end)) { sv_push_n(inner, s + i + 2, end - 1 - (i + 2)); i = end; }
            else {
                size_t depth = 1, j = i + 2;
                while (j < n && depth > 0) { depth += (s[j] == '(') - (s[j] == ')'); j++; }
                sv_push_n(inner, s + i + 2, (j > i + 2 ? j - 1 : i + 2) - (i + 2)); i = j;
            }
            buf_puts(out, GUARD_DYN_MARK);
        } else if (c == '`' && lex_backtick(s, i, n, out, inner, &end)) { i = end; }
        else if (c == '$' && i + 1 < n && (isalnum((unsigned char)s[i + 1]) || strchr("_{@*#?", s[i + 1]))) {
            size_t j = i + 1;
            if (s[j] == '{') { const char *p = (const char *)memchr(s + j, '}', n - j); j = p ? (size_t)(p - s) + 1 : n; }
            else j = scan_var_end(s, j, n);
            buf_puts(out, GUARD_DYN_MARK); i = j;
        } else { buf_push_c(out, c); i++; }
    }
}

static void lex_push_word(LexCtx *cx) {
    if (!cx->has_word) return;
    StrVec *dst = cx->next_redir ? &cx->cmd.redirects : cx->next_herestr ? &cx->cmd.herestrings : &cx->cmd.words;
    sv_push_n(dst, cx->word.data ? cx->word.data : "", cx->word.len);
    cx->next_redir = cx->next_herestr = cx->has_word = false;
    buf_clear(&cx->word);
}

static void lex_end_cmd(LexCtx *cx, bool pipe_out) {
    lex_push_word(cx);
    if (cx->cmd.words.len || cx->cmd.redirects.len || cx->cmd.heredocs.len) {
        if (cx->out->n_cmds >= cx->out->cap_cmds) {
            cx->out->cmds = (LexCmd *)vec_grow(cx->out->cmds, &cx->out->cap_cmds, sizeof(LexCmd), 8);
        }
        size_t idx = cx->out->n_cmds;
        cx->out->cmds[cx->out->n_cmds++] = cx->cmd;
        for (size_t k = 0; k < cx->n_ph; k++) if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = idx;
    } else {
        lex_cmd_free(&cx->cmd);
        for (size_t k = 0; k < cx->n_ph; k++) if (cx->ph[k].cmd_idx == SIZE_MAX) cx->ph[k].cmd_idx = SIZE_MAX - 1;
    }
    memset(&cx->cmd, 0, sizeof(cx->cmd));
    cx->cmd.piped_into = pipe_out;
}

static size_t lex_read_heredocs(LexCtx *cx, const char *src, size_t i, size_t n) {
    for (size_t k = 0; k < cx->n_ph; k++) {
        Buf body; buf_init(&body);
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
            char msg[128]; snprintf(msg, sizeof(msg), "heredoc %.64s is not closed", cx->ph[k].delim);
            sv_push(&cx->out->unknowns, msg);
        }
        if (cx->ph[k].cmd_idx < cx->out->n_cmds) {
            sv_push_n(&cx->out->cmds[cx->ph[k].cmd_idx].heredocs, body.data ? body.data : "", body.len);
        }
        buf_free(&body); free(cx->ph[k].delim);
    }
    cx->n_ph = 0;
    return i;
}

static size_t lex_paren_subst(LexCtx *cx, const char *src, size_t start, size_t n, const char *err, bool dyn) {
    size_t e = 0;
    if (!match_delim(src, start, n, false, &e)) { sv_push(&cx->out->unknowns, err); return n; }
    sv_push_n(&cx->out->inner, src + start, e - 1 - start);
    if (dyn) { cx->has_word = true; buf_puts(&cx->word, GUARD_DYN_MARK); }
    return e;
}

static size_t lex_dollar(LexCtx *cx, const char *src, size_t i, size_t n) {
    if (i + 2 < n && src[i + 1] == '(' && src[i + 2] == '(') {
        size_t e = 0;
        if (!match_delim(src, i + 2, n, false, &e)) { sv_push(&cx->out->unknowns, "unbalanced $(( ))"); return n; }
        cx->has_word = true; buf_push_c(&cx->word, '0');
        return (e < n && src[e] == ')') ? e + 1 : e;
    }
    if (i + 1 < n && src[i + 1] == '(') return lex_paren_subst(cx, src, i + 2, n, "unbalanced $( )", true);
    if (i + 1 < n && src[i + 1] == '{') {
        const char *p = (const char *)memchr(src + i + 2, '}', n - i - 2);
        if (!p) { sv_push(&cx->out->unknowns, "unbalanced ${ }"); return n; }
        cx->has_word = true; buf_puts(&cx->word, GUARD_DYN_MARK);
        return (size_t)(p - src) + 1;
    }
    if (i + 1 < n && src[i + 1] == '\'') {
        size_t j = i + 2;
        for (cx->has_word = true; j < n && src[j] != '\'';) {
            if (src[j] == '\\' && j + 1 < n) { buf_push_c(&cx->word, src[j + 1]); j += 2; }
            else buf_push_c(&cx->word, src[j++]);
        }
        if (j < n) return j + 1;
        sv_push(&cx->out->unknowns, "unbalanced $'"); return n;
    }
    if (i + 1 < n && (isalnum((unsigned char)src[i + 1]) || strchr("_@*#?$!-", src[i + 1]))) {
        cx->has_word = true; buf_puts(&cx->word, GUARD_DYN_MARK);
        return scan_var_end(src, i + 1, n);
    }
    cx->has_word = true; buf_push_c(&cx->word, '$');
    return i + 1;
}

static size_t lex_redir(LexCtx *cx, const char *src, size_t i, size_t n) {
    bool num = cx->has_word && cx->word.len > 0;
    for (size_t k = 0; num && k < cx->word.len; k++) num = isdigit((unsigned char)cx->word.data[k]);
    if (cx->has_word && !num) lex_push_word(cx);
    else { buf_clear(&cx->word); cx->has_word = false; }

    if (i + 2 < n && src[i] == '<' && src[i + 1] == '<' && src[i + 2] == '<') { cx->next_herestr = true; return i + 3; }
    if (i + 1 < n && src[i] == '<' && src[i + 1] == '<') {
        size_t j = i + 2;
        bool strip = (j < n && src[j] == '-');
        if (strip) j++;
        while (j < n && (src[j] == ' ' || src[j] == '\t')) j++;
        Buf delim; buf_init(&delim);
        for (; j < n && !strchr(" \t\r\n;&|<>()", src[j]); j++) if (!strchr("'\"\\", src[j])) buf_push_c(&delim, src[j]);
        if (delim.len == 0) { sv_push(&cx->out->unknowns, "heredoc without delimiter"); buf_free(&delim); }
        else {
            if (cx->n_ph >= cx->cap_ph) cx->ph = (PendingHeredoc *)vec_grow(cx->ph, &cx->cap_ph, sizeof(*cx->ph), 4);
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

static void lex_script(const char *src, LexResult *out) {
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
            cx.has_word = true;
            const char *p = (const char *)memchr(src + i + 1, '\'', n - i - 1);
            e = p ? (size_t)(p - src) : n;
            if (!p) sv_push(&out->unknowns, "unbalanced single quote");
            buf_push(&cx.word, src + i + 1, e - (i + 1)); i = p ? e + 1 : n;
        } else if (c == '"') {
            cx.has_word = true;
            if (match_delim(src, i + 1, n, true, &e)) { unquote_double(src + i + 1, e - (i + 1), &cx.word, &out->inner); i = e + 1; }
            else { sv_push(&out->unknowns, "unbalanced double quote"); buf_push(&cx.word, src + i + 1, n - i - 1); i = n; }
        } else if (c == '`') {
            if (lex_backtick(src, i, n, &cx.word, &out->inner, &e)) { cx.has_word = true; i = e; }
            else { sv_push(&out->unknowns, "unbalanced backtick"); i = n; }
        } else if (c == '$') { i = lex_dollar(&cx, src, i, n); }
        else if ((c == '<' || c == '>') && i + 1 < n && src[i + 1] == '(' && !cx.has_word) {
            i = lex_paren_subst(&cx, src, i + 2, n, "unbalanced process substitution", true);
        } else if (c == '(' && !cx.has_word) {
            i = (i + 1 < n && src[i + 1] == ')') ? i + 2 : lex_paren_subst(&cx, src, i + 1, n, "unbalanced ( )", false);
        } else if (c == ')') { lex_push_word(&cx); i++; }
        else if (c == ';' || c == '&' || c == '|') {
            if (c == '&' && i + 1 < n && src[i + 1] == '>') {
                lex_push_word(&cx); cx.next_redir = true; i += (i + 2 < n && src[i + 2] == '>') ? 3 : 2;
            } else if (i + 1 < n && src[i + 1] == c) { lex_end_cmd(&cx, false); i += 2; }
            else if (c == '|' && i + 1 < n && src[i + 1] == '&') { lex_end_cmd(&cx, true); i += 2; }
            else { lex_end_cmd(&cx, c == '|'); i++; }
        } else if (c == '<' || c == '>') { i = lex_redir(&cx, src, i, n); }
        else { cx.has_word = true; buf_push_c(&cx.word, c); i++; }
    }

    lex_end_cmd(&cx, false);
    for (size_t k = 0; k < cx.n_ph; k++) {
        char msg[128]; snprintf(msg, sizeof(msg), "heredoc %.64s has no body", cx.ph[k].delim);
        sv_push(&out->unknowns, msg);
        if (cx.ph[k].cmd_idx < out->n_cmds) sv_push(&out->cmds[cx.ph[k].cmd_idx].heredocs, "");
        free(cx.ph[k].delim);
    }
    free(cx.ph); buf_free(&cx.word);
}

/* ---------- Pattern Predicates & Helpers ---------- */

static const char *path_base(const char *w) { const char *sl = strrchr(w, '/'); return sl ? sl + 1 : w; }
static bool has_dyn(const char *s) { return s && strstr(s, GUARD_DYN_MARK) != NULL; }
static bool is_ident_start(char c) { return isalpha((unsigned char)c) || c == '_'; }
static bool is_word_ch(char c) { return isalnum((unsigned char)c) || c == '_'; }

static bool in_strv(const char *s, const char *const *v) {
    for (; v && *v; v++) if (strcmp(s, *v) == 0) return true;
    return false;
}

static bool in_words(const char *s, const char *words) {
    if (!s || !s[0] || !words || strchr(s, ' ')) return false;
    size_t len = strlen(s);
    for (const char *p = words; *p;) {
        const char *sp = strchr(p, ' ');
        size_t wlen = sp ? (size_t)(sp - p) : strlen(p);
        if (wlen == len && memcmp(p, s, len) == 0) return true;
        if (!sp) break;
        p = sp + 1;
    }
    return false;
}

static const char *first_arg_words(char *const *args, size_t n, const char *words) {
    for (size_t i = 0; i < n; i++) if (in_words(args[i], words)) return args[i];
    return NULL;
}

static bool any_arg_prefix(char *const *args, size_t n, const char *pfx) {
    size_t plen = strlen(pfx);
    for (size_t i = 0; i < n; i++) if (strncmp(args[i], pfx, plen) == 0) return true;
    return false;
}

static bool has_short_flag(char *const *args, size_t n, char ch) {
    for (size_t i = 0; i < n; i++) if (args[i][0] == '-' && isalpha((unsigned char)args[i][1]) && strchr(args[i] + 1, ch)) return true;
    return false;
}

static bool is_assign(const char *s, bool shell_ok) {
    if (!is_ident_start(s[0])) return false;
    size_t i = 1;
    while (is_word_ch(s[i])) i++;
    if (shell_ok && s[i] == '[') {
        const char *rb = strchr(s + i + 1, ']');
        if (!rb) return false;
        i = (size_t)(rb - s) + 1;
    }
    if (shell_ok && s[i] == '+') i++;
    return s[i] == '=';
}

static bool is_valued_eq_opt(const char *s) {
    if (s[0] != '-') return false;
    size_t i = (s[1] == '-') ? 2 : 1;
    if (!isalpha((unsigned char)s[i])) return false;
    while (is_word_ch(s[i]) || s[i] == '-') i++;
    return s[i] == '=';
}

static bool is_alpha_c_opt(const char *s, bool last_only) {
    size_t len = strlen(s);
    if (len < 2 || s[0] != '-' || s[1] == '-' || (last_only && s[len - 1] != 'c')) return false;
    bool has_c = false;
    for (size_t i = 1; s[i]; i++) { if (!isalpha((unsigned char)s[i])) return false; if (s[i] == 'c') has_c = true; }
    return has_c;
}

static bool is_mkfs_cmd(const char *s) {
    if (strcmp(s, "mkfs") == 0) return true;
    if (strncmp(s, "mkfs.", 5) != 0 || !s[5]) return false;
    for (size_t i = 5; s[i]; i++) if (!is_word_ch(s[i])) return false;
    return true;
}

static bool is_rsync_remote(const char *s) {
    if (strncmp(s, "rsync://", 8) == 0) return true;
    if (!s[0] || strchr("/.~-", s[0])) return false;
    for (size_t i = 1; s[i]; i++) { if (s[i] == '/') return false; if (s[i] == ':') return true; }
    return false;
}

static bool has_tok(const char *hay, const char *tok, bool ci, bool start_wb, bool end_wb) {
    size_t tlen = strlen(tok), hlen = strlen(hay);
    if (tlen == 0 || hlen < tlen) return false;
    for (size_t i = 0; i + tlen <= hlen; i++) {
        bool eq = ci ? (strncasecmp(hay + i, tok, tlen) == 0) : (memcmp(hay + i, tok, tlen) == 0);
        if (eq && !(start_wb && i > 0 && is_word_ch(hay[i - 1])) &&
            !(end_wb && i + tlen < hlen && is_word_ch(hay[i + tlen]))) return true;
    }
    return false;
}

static bool has_any_tok(const char *hay, const char *const *toks, bool ci, bool swb, bool ewb) {
    for (size_t i = 0; toks[i]; i++) if (has_tok(hay, toks[i], ci, swb, ewb)) return true;
    return false;
}

static bool code_has_delete(const char *s) {
    static const char *const CODE_DEL[] = {
        "rmtree", "os.remove", "os.unlink", "os.rmdir", "removedirs", "unlinkSync", "rmSync",
        "rmdirSync", "fs.rm", "fs.unlink", "promises.rm", "rimraf", "FileUtils.rm",
        "File.delete", "Remove-Item", "shutil.move", NULL
    };
    return has_any_tok(s, CODE_DEL, false, true, true) ||
           has_tok(s, ".unlink(", false, false, false) || has_tok(s, "truncate(", false, true, false);
}

static bool code_has_spawn(const char *s) {
    static const char *const CODE_SPAWN[] = {
        "os.system", "subprocess", "popen", "Popen", "child_process", "execSync", "spawnSync",
        "Bun.spawn", "Deno.Command", "IO.popen", "Open3", "shell_exec", "passthru",
        "proc_open", "do shell script", "Start-Process", "Invoke-Expression", NULL
    };
    static const char *const CALLS[] = { "exec(", "spawn(", "system(", NULL };
    if (has_any_tok(s, CODE_SPAWN, false, true, true) || has_any_tok(s, CALLS, false, true, false)) return true;
    const char *bt1 = strchr(s, '`');
    return bt1 && strchr(bt1 + 1, '`') != NULL;
}

static bool code_has_net(const char *s) {
    static const char *const CODE_NET[] = {
        "urllib", "requests.", "http.client", "httpx", "aiohttp", "socket.", "fetch(",
        "http.get", "http.request", "https.get", "https.request", "net.connect",
        "XMLHttpRequest", "Net::HTTP", "open-uri", "LWP::", "IO::Socket", "curl_",
        "Invoke-WebRequest", "Invoke-RestMethod", "websocket", NULL
    };
    if (has_any_tok(s, CODE_NET, true, true, false)) return true;
    const char *fgc = strstr(s, "file_get_contents(");
    return fgc && (has_tok(fgc, "http://", true, false, false) || has_tok(fgc, "https://", true, false, false));
}

static bool has_fork_bomb(const char *src) {
    size_t n = strlen(src);
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '\'' || src[i] == '"') {
            for (char q = src[i++]; i < n && src[i] != q; i++) if (src[i] == '\\' && q == '"') i++;
            continue;
        }
        if (src[i] == '(' && i + 1 < n && src[i + 1] == ')' && i > 0) {
            size_t s = i, j = i + 2;
            while (s > 0 && (is_word_ch(src[s - 1]) || src[s - 1] == ':' || src[s - 1] == '.')) s--;
            size_t flen = i - s, k = 0, depth = 1, hits = 0;
            while (flen > 0 && j < n && (src[j] == ' ' || src[j] == '\t')) j++;
            if (flen == 0 || j >= n || src[j] != '{') continue;
            for (k = j + 1; k < n && depth > 0; k++) depth += (src[k] == '{') - (src[k] == '}');
            bool has_pipe_bg = false;
            for (size_t p = j + 1; p + flen <= k; p++) {
                if (src[p] == '|' || src[p] == '&') has_pipe_bg = true;
                if (memcmp(src + p, src + s, flen) == 0) hits++;
            }
            if (hits >= 2 && has_pipe_bg) return true;
        }
    }
    return false;
}

/* ---------- Wrappers, Packages, Destructive & Network Rules ---------- */

typedef struct { const char *name, *valued; int positional; bool privileged, join_as_script, su; } WrapperSpec;

static const WrapperSpec WRAPPERS[] = {
    { "sudo", "-u -g -C -D -h -p -r -t -U -T --user --group --chdir --prompt --host "
              "--role --type --other-user --close-from --command-timeout", 0, true, false, false },
    { "doas", "-u -C", 0, true, false, false }, { "pkexec", "--user", 0, true, false, false },
    { "run0", "-u --user -g --group --chdir -D", 0, true, false, false },
    { "command", NULL, 0, false, false, false }, { "builtin", NULL, 0, false, false, false }, { "nohup", NULL, 0, false, false, false },
    { "setsid", NULL, 0, false, false, false },  { "unbuffer", NULL, 0, false, false, false }, { "chronic", NULL, 0, false, false, false },
    { "exec", "-a", 0, false, false, false },    { "time", "-f -o --format --output", 0, false, false, false },
    { "nice", "-n --adjustment", 0, false, false, false }, { "ionice", "-c -n -p -P -u --class --classdata", 0, false, false, false },
    { "stdbuf", "-i -o -e", 0, false, false, false },      { "caffeinate", "-t -w", 0, false, false, false },
    { "chroot", "--userspec --groups", 1, true, false, false },
    { "timeout", "-k -s --kill-after --signal", 1, false, false, false },
    { "flock", "-w -E --timeout --conflict-exit-code", 1, false, false, false },
    { "xargs", "-I -i -n -P -L -l -d -E -e -s -a --max-args --max-procs "
               "--max-lines --delimiter --arg-file --replace --eof --max-chars", 0, false, false, false },
    { "strace", "-o -e -p -s -u", 0, false, false, false }, { "ltrace", "-o -e -p -s -u", 0, false, false, false },
    { "watch", "-n -d --interval", 0, false, true, false },  { "sg", NULL, 1, false, true, false },
    { "su", "-c -s -g -G --command --shell", 0, true, false, true },
};

static size_t git_skip_global(char *const *args, size_t n) {
    size_t j = 0;
    while (j < n) {
        if (in_words(args[j], "-C -c --git-dir --work-tree --namespace --exec-path")) j += 2;
        else if (args[j][0] == '-') j++;
        else break;
    }
    return j < n ? j : n;
}

static void analyze_destructive(const char *name, char *const *w, size_t nw, AnalysisState *st) {
    static const char *const DESTRUCTIVE_CMDS[] = { "rm", "rmdir", "unlink", "shred", "wipefs", "srm", "blkdiscard", NULL };
    static const char *const GIT_DESTRUCTIVE[] = { "filter-branch", "filter-repo", "rm", NULL };
    char *const *args = w + 1;
    size_t n = nw > 0 ? nw - 1 : 0;

    if (in_strv(name, DESTRUCTIVE_CMDS) || is_mkfs_cmd(name)) flag_destructive(st, "%s deletes data", name);
    if (strcmp(name, "dd") == 0 && any_arg_prefix(args, n, "of=")) flag_destructive(st, "dd writes over a file or device");
    if (strcmp(name, "truncate") == 0) flag_destructive(st, "truncate rewrites a file");
    if (in_words(name, "chmod chown chgrp")) {
        if (has_short_flag(args, n, 'R') || first_arg_words(args, n, "--recursive")) flag_destructive(st, "%s -R changes a whole tree", name);
        const char *m = strcmp(name, "chmod") == 0 ? first_arg_words(args, n, "777 0777 a+rwx") : NULL;
        if (m) flag_destructive(st, "chmod %s opens permissions", m);
    }
    if (in_words(name, "kill pkill killall")) {
        if (first_arg_words(args, n, "-9 -KILL -SIGKILL")) flag_destructive(st, "%s -9 terminates processes", name);
        else flag_approval(st, 3, "%s signals processes", name);
    }
    if (strcmp(name, "mv") == 0 && n >= 2 && in_words(args[n - 1], "/ ~ /*")) flag_destructive(st, "mv into / or ~");
    if (strcmp(name, "rsync") == 0 && (any_arg_prefix(args, n, "--delete") || first_arg_words(args, n, "--remove-source-files"))) {
        flag_destructive(st, "rsync --delete");
    }
    if (strcmp(name, "crontab") == 0 && has_short_flag(args, n, 'r')) flag_destructive(st, "crontab -r");
    if (strcmp(name, "git") != 0) return;
    size_t gi = git_skip_global(args, n);
    if (gi >= n) return;
    const char *sub = args[gi];
    char *const *rest = args + gi + 1;
    size_t nr = n - gi - 1;
    bool gf = has_short_flag(rest, nr, 'f') || first_arg_words(rest, nr, "--force");
    if (strcmp(sub, "reset") == 0 && first_arg_words(rest, nr, "--hard")) flag_destructive(st, "git reset --hard");
    else if (strcmp(sub, "clean") == 0 && gf) flag_destructive(st, "git clean -f");
    else if (strcmp(sub, "push") == 0 &&
             (gf || has_short_flag(rest, nr, 'd') || first_arg_words(rest, nr, "--mirror --delete") ||
              any_arg_prefix(rest, nr, "--force-with-lease") || any_arg_prefix(rest, nr, "+")))
        flag_destructive(st, "git push --force/--delete");
    else if (strcmp(sub, "checkout") == 0 && first_arg_words(rest, nr, "-- . -f --force")) flag_destructive(st, "git checkout discards changes");
    else if (strcmp(sub, "restore") == 0) flag_destructive(st, "git restore discards changes");
    else if (strcmp(sub, "switch") == 0 && (gf || first_arg_words(rest, nr, "--discard-changes"))) flag_destructive(st, "git switch --discard-changes");
    else if (strcmp(sub, "branch") == 0 && (gf || has_short_flag(rest, nr, 'D') || (has_short_flag(rest, nr, 'd') && has_short_flag(rest, nr, 'f'))))
        flag_destructive(st, "git branch -D");
    else if (strcmp(sub, "stash") == 0 && nr > 0 && in_words(rest[0], "drop clear")) flag_destructive(st, "git stash %s", rest[0]);
    else if (in_strv(sub, GIT_DESTRUCTIVE)) flag_destructive(st, "git %s", sub);
    else if (strcmp(sub, "update-ref") == 0 && has_short_flag(rest, nr, 'd')) flag_destructive(st, "git update-ref -d");
    else if (strcmp(sub, "reflog") == 0 && nr > 0 && in_words(rest[0], "expire delete")) flag_destructive(st, "git reflog %s", rest[0]);
    else if (strcmp(sub, "gc") == 0 && any_arg_prefix(rest, nr, "--prune")) flag_destructive(st, "git gc --prune");
}

static const char *const GIT_NET[] = {
    "clone", "fetch", "pull", "push", "ls-remote", "submodule", "remote", "archive", NULL
};

static bool pkg_has_subcommand(const char *name, const char *sub) {
    static const struct { const char *name, *subs; } PKG_MGRS[] = {
        { "npm", "install i add ci update up upgrade publish exec x login adduser view info outdated audit dlx create init" },
        { "pnpm", "install i add update up publish dlx fetch create outdated audit" },
        { "yarn", "install add up upgrade publish dlx create outdated audit npm" },
        { "bun", "install i add update publish x create outdated upgrade" },
        { "pip", "install download index search" },    { "pip3", "install download index search" },
        { "uv", "add sync lock pip run tool python" }, { "poetry", "install add update lock publish" },
        { "pipx", "install run upgrade" },             { "cargo", "install fetch update publish search add" },
        { "go", "get install mod" },                   { "gem", "install update push fetch" },
        { "bundle", "install update" },                { "composer", "install update require" },
        { "apt", "install update upgrade download full-upgrade" },
        { "apt-get", "install update upgrade download dist-upgrade source" },
        { "brew", "install update upgrade fetch tap reinstall" },
        { "dnf", "install update upgrade download" },  { "yum", "install update upgrade" },
        { "pacman", "-S -Sy -Syu -Su" },               { "apk", "add update upgrade fetch" },
        { "snap", "install refresh" },                 { "flatpak", "install update" },
        { "docker", "pull push login search build" },  { "podman", "pull push login search build" },
        { "hg", "clone pull push" },                   { "svn", "checkout co update up commit" },
    };
    if (strcmp(name, "git") == 0) return sub ? in_strv(sub, GIT_NET) : true;
    for (size_t i = 0; i < sizeof(PKG_MGRS) / sizeof(PKG_MGRS[0]); i++) {
        if (strcmp(PKG_MGRS[i].name, name) == 0) return sub ? in_words(sub, PKG_MGRS[i].subs) : true;
    }
    return false;
}

static bool git_is_local_form(const char *sub, char *const *rest, size_t n) {
    const char *op = NULL;
    for (size_t i = 0; i < n; i++) if (rest[i][0] != '-') { op = rest[i]; break; }
    if (strcmp(sub, "remote") == 0) {
        if (op && (strcmp(op, "update") == 0 || strcmp(op, "prune") == 0)) return false;
        if (op && strcmp(op, "show") == 0) return first_arg_words(rest, n, "-n") != NULL;
        return !(op && strcmp(op, "set-head") == 0 && first_arg_words(rest, n, "-a --auto"));
    }
    if (strcmp(sub, "submodule") == 0) return !op || !in_words(op, "update add sync");
    return strcmp(sub, "archive") == 0 && !any_arg_prefix(rest, n, "--remote");
}

static void analyze_network(const char *name, char *const *w, size_t nw, AnalysisState *st) {
    static const char *const NET_CMDS[] = {
        "curl", "wget", "wget2", "fetch", "nc", "ncat", "netcat", "socat", "telnet", "ssh", "scp",
        "sftp", "ftp", "lftp", "aria2c", "http", "https", "httpie", "xh", "dig", "nslookup", "host",
        "ping", "ping6", "traceroute", "mtr", "whois", "gh", "aws", "gcloud", "gsutil", "az",
        "kubectl", "helm", "terraform", "npx", "pnpx", "bunx", "yt-dlp", "openssl", NULL
    };
    if (in_strv(name, NET_CMDS)) { flag_network(st, "%s", name); return; }
    if (strcmp(name, "rsync") == 0) {
        for (size_t i = 1; i < nw; i++) if (is_rsync_remote(w[i])) { flag_network(st, "rsync to a remote host"); return; }
    }
    if (!pkg_has_subcommand(name, NULL)) return;
    char *const *rest = w + 1;
    size_t nr = nw > 0 ? nw - 1 : 0;
    const char *sub = NULL;
    if (strcmp(name, "git") == 0) {
        size_t gi = git_skip_global(rest, nr);
        if (gi < nr) { sub = rest[gi]; if (git_is_local_form(sub, rest + gi + 1, nr - gi - 1)) return; }
    } else if (strcmp(name, "pacman") == 0) {
        for (size_t i = 0; i < nr; i++) if (strncmp(rest[i], "-S", 2) == 0) { sub = rest[i]; break; }
    } else {
        for (size_t i = 0; i < nr; i++) {
            if (rest[i][0] != '-' && !(i > 0 && in_words(rest[i - 1], "--prefix -C --dir --cwd"))) { sub = rest[i]; break; }
        }
    }
    if (sub && pkg_has_subcommand(name, sub)) flag_network(st, "%s %s", name, sub);
    else if (strcmp(name, "yarn") == 0 && !sub) flag_network(st, "yarn install");
}

static void analyze_interpreter(const char *name, const char *fam, char *const *w,
                                size_t nw, const LexCmd *cmd, AnalysisState *st) {
    static const struct { const char *fam, *flags, *att, *valued; bool py; } tbl[] = {
        { "python", "-c", "-c", "-W -X -m --check-hash-based-pycs", true },
        { "node", "-e --eval -p --print", "-e", "-r --require --import --loader --experimental-loader --conditions -C --env-file --title --max-old-space-size", false },
        { "deno", "eval", NULL, "-c --config --import-map --lock --reload", false },
        { "bun", "-e --eval", "-e", "-r --preload --conditions --env-file -c --config --cwd", false },
        { "perl", "-e -E", "-e", "-I -x", false },
        { "ruby", "-e", "-e", "-r -I -C -E --encoding -F -K", false },
        { "lua", "-e", "-e", "-l", false },
        { "osascript", "-e", NULL, "-l -s", false },
        { "php", "-r", "-r", "-c -d -f -z", false },
        { "pwsh", "-c -Command", NULL, "-ExecutionPolicy -ep -WorkingDirectory -wd -InputFormat -OutputFormat", false },
        { "powershell", "-c -Command", NULL, "-ExecutionPolicy -ep -WorkingDirectory -wd -InputFormat -OutputFormat", false },
    };
    const char *inline_code = NULL;
    bool has_file = false;
    for (size_t si = 0; si < sizeof(tbl) / sizeof(tbl[0]); si++) {
        if (strcmp(tbl[si].fam, fam) != 0) continue;
        for (size_t j = 1; j < nw; j++) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { if (j + 1 < nw) has_file = true; break; }
            if (strcmp(a, "-") == 0) { has_file = true; break; }
            if (in_words(a, tbl[si].flags) || (tbl[si].py && is_alpha_c_opt(a, true))) {
                inline_code = (j + 1 < nw) ? w[j + 1] : ""; break;
            }
            if ((strcmp(fam, "node") == 0 || strcmp(fam, "bun") == 0) &&
                (strncmp(a, "--eval=", 7) == 0 || strncmp(a, "--print=", 8) == 0)) {
                inline_code = strchr(a, '=') + 1; break;
            }
            if (tbl[si].att && strncmp(a, tbl[si].att, 2) == 0 && a[2]) { inline_code = a + 2; break; }
            if (a[0] != '-') { has_file = true; break; }
            if (tbl[si].valued && in_words(a, tbl[si].valued) && j + 1 < nw) j++;
        }
        break;
    }

    size_t nhd = cmd ? cmd->heredocs.len : 0, nhs = cmd ? cmd->herestrings.len : 0;
    if (!inline_code && nhd == 0 && nhs == 0) {
        if (cmd && cmd->piped_into && !has_file) flag_approval(st, 2, "pipes a script into %s", name);
        return;
    }
    for (size_t bi = 0; bi < (inline_code ? 1 : 0) + nhd + nhs; bi++) {
        size_t idx = bi - (inline_code ? 1 : 0);
        const char *b = (inline_code && bi == 0) ? inline_code : (idx < nhd ? cmd->heredocs.items[idx] : cmd->herestrings.items[idx - nhd]);
        if (has_dyn(b)) flag_approval(st, 2, "%s runs code only known at run time", name);
        if (code_has_delete(b)) flag_destructive(st, "%s code deletes files", name);
        if (code_has_spawn(b)) flag_approval(st, 2, "%s code starts other programs", name);
        if (code_has_net(b)) flag_network(st, "%s code uses the network", name);
    }
}

static char *join_words_replace_dyn(char *const *words, size_t n, const char *dyn_repl) {
    Buf b; buf_init(&b);
    size_t mlen = strlen(GUARD_DYN_MARK);
    for (size_t i = 0; i < n; i++) {
        if (i > 0) buf_push_c(&b, ' ');
        for (const char *s = words[i]; *s;) {
            if (dyn_repl && strncmp(s, GUARD_DYN_MARK, mlen) == 0) { buf_puts(&b, dyn_repl); s += mlen; }
            else buf_push_c(&b, *s++);
        }
    }
    return buf_take(&b, NULL);
}

static void analyze_script(const char *src, AnalysisState *st, int depth);
static void analyze_dyn_str(const char *s, AnalysisState *st, int depth) {
    char *tmp[1] = { (char *)s }, *safe = join_words_replace_dyn(tmp, 1, "x");
    analyze_script(safe, st, depth + 1); free(safe);
}

static void analyze_simple(char *const *words, size_t n_words, const LexCmd *cmd, AnalysisState *st, int depth) {
    static const char *const KEYWORDS[] = {
        "!", "{", "}", "if", "then", "elif", "else", "fi", "while", "until", "do", "done", "case", "esac", "function", "select", "coproc", NULL
    };
    static const char *const SHELLS[] = { "bash", "sh", "zsh", "dash", "ksh", "ash", "mksh", "busybox", "fish", NULL };
    static const char *const INTERPRETERS[] = {
        "python", "python2", "python3", "node", "nodejs", "deno", "bun", "perl", "ruby", "php", "lua", "osascript", "pwsh", "powershell", NULL
    };

    size_t start = 0;
    while (start < n_words && (is_assign(words[start], true) || in_strv(words[start], KEYWORDS))) start++;
    if (start >= n_words) return;
    char *const *w = words + start; size_t nw = n_words - start;
    if (strcmp(w[0], "for") == 0 || strcmp(w[0], "in") == 0) return;
    if (has_dyn(w[0])) { flag_approval(st, 2, "command name is computed at run time"); return; }
    const char *name = path_base(w[0]);

    if (strcmp(name, "env") == 0) {
        size_t j = 1;
        for (; j < nw;) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { j++; break; }
            const char *head = in_words(a, "-S --split-string") ? "" : (strncmp(a, "--split-string=", 15) == 0) ? a + 15
                             : (strncmp(a, "-S", 2) == 0 && a[2]) ? a + 2 : NULL;
            if (head) {
                char *tail = join_words_replace_dyn(w + j + 1, nw - j - 1, NULL);
                Buf b; buf_init(&b); buf_printf(&b, "%s%s%s", head, (head[0] && tail[0]) ? " " : "", tail);
                analyze_script(b.data ? b.data : "", st, depth + 1); buf_free(&b); free(tail); return;
            }
            if (in_words(a, "-u -C --unset --chdir")) j += 2;
            else if (a[0] == '-' || is_assign(a, false)) j++; else break;
        }
        if (j < nw) analyze_simple(w + j, nw - j, cmd, st, depth + 1);
        return;
    }

    const WrapperSpec *wrap = NULL;
    for (size_t i = 0; i < sizeof(WRAPPERS) / sizeof(WRAPPERS[0]); i++) if (strcmp(WRAPPERS[i].name, name) == 0) { wrap = &WRAPPERS[i]; break; }
    if (wrap) {
        if (wrap->privileged) flag_approval(st, 3, "runs as another user (%s)", name);
        size_t j = 1;
        for (int pos = wrap->positional; j < nw;) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { j++; break; }
            if (wrap->su && in_words(a, "-c --command")) { analyze_script((j + 1 < nw) ? w[j + 1] : "", st, depth + 1); return; }
            if (wrap->valued && in_words(a, wrap->valued)) { j += 2; continue; }
            if (is_valued_eq_opt(a)) { j++; continue; }
            if (a[0] == '-' && a[1]) {
                size_t alen = strlen(a); char so[3] = { '-', a[alen - 1], '\0' };
                j += (a[1] != '-' && alen > 2 && wrap->valued && in_words(so, wrap->valued)) ? 2 : 1;
            } else if (pos > 0) { pos--; j++; } else break;
        }
        if (wrap->su || j >= nw) return;
        if (wrap->join_as_script) {
            char *joined = join_words_replace_dyn(w + j, nw - j, NULL);
            analyze_script(joined, st, depth + 1); free(joined);
        } else analyze_simple(w + j, nw - j, cmd, st, depth + 1);
        return;
    }

    if (strcmp(name, "eval") == 0) {
        char *raw = join_words_replace_dyn(w + 1, nw - 1, NULL);
        if (has_dyn(raw)) flag_approval(st, 2, "eval of text only known at run time");
        free(raw);
        char *safe = join_words_replace_dyn(w + 1, nw - 1, "x");
        analyze_script(safe, st, depth + 1); free(safe); return;
    }

    if (in_strv(name, SHELLS)) {
        if (strcmp(name, "busybox") == 0) { if (nw > 1) analyze_simple(w + 1, nw - 1, cmd, st, depth + 1); return; }
        size_t j = 1; const char *inline_s = NULL;
        while (j < nw) {
            const char *a = w[j];
            if (strcmp(a, "-c") == 0 || is_alpha_c_opt(a, false)) { inline_s = (j + 1 < nw) ? w[j + 1] : ""; break; }
            if (in_words(a, "-o +o --rcfile --init-file")) j += 2; else if (a[0] == '-' || a[0] == '+') j++; else break;
        }
        if (inline_s) {
            if (has_dyn(inline_s)) flag_approval(st, 2, "%s -c runs text only known at run time", name);
            analyze_dyn_str(inline_s, st, depth); return;
        }
        bool has_file = (j < nw), piped = cmd && cmd->piped_into;
        size_t nhd = cmd ? cmd->heredocs.len : 0, nhs = cmd ? cmd->herestrings.len : 0;
        for (size_t k = 0; k < nhd; k++) analyze_script(cmd->heredocs.items[k], st, depth + 1);
        for (size_t k = 0; k < nhs; k++) {
            const char *hs = cmd->herestrings.items[k];
            if (has_dyn(hs)) flag_approval(st, 2, "%s reads text only known at run time", name);
            analyze_dyn_str(hs, st, depth);
        }
        if (!has_file && nhd == 0 && nhs == 0) {
            if (piped) flag_approval(st, 2, "pipes a script into %s", name);
            else if (cmd && cmd->redirects.len > 0) flag_approval(st, 2, "%s reads a script from a file redirect", name);
        }
        return;
    }

    char fam[64]; snprintf(fam, sizeof(fam), "%s", name);
    for (size_t fl = strlen(fam); fl > 0 && (isdigit((unsigned char)fam[fl - 1]) || fam[fl - 1] == '.');) fam[--fl] = '\0';
    if (in_strv(fam, INTERPRETERS) || in_strv(name, INTERPRETERS)) { analyze_interpreter(name, fam, w, nw, cmd, st); return; }

    if (strcmp(name, "find") == 0) {
        for (size_t j = 1; j < nw; j++) {
            if (strcmp(w[j], "-delete") == 0) flag_destructive(st, "find -delete");
            if (in_words(w[j], "-exec -execdir -ok -okdir")) {
                StrVec iv = { 0 }; size_t k = j + 1;
                for (; k < nw && strcmp(w[k], ";") != 0 && strcmp(w[k], "+") != 0; k++) sv_push(&iv, strcmp(w[k], "{}") == 0 ? "FILE" : w[k]);
                if (iv.len > 0) analyze_simple(iv.items, iv.len, cmd, st, depth + 1);
                sv_free(&iv); j = k;
            }
        }
        return;
    }

    analyze_destructive(name, w, nw, st); analyze_network(name, w, nw, st);
}

static void analyze_script(const char *src, AnalysisState *st, int depth) {
    static const char *const RAW_DEVS[] = { "/dev/sd", "/dev/nvme", "/dev/disk", "/dev/hd", "/dev/vd", "/dev/xvd", "/dev/mmcblk", "/dev/rdisk", NULL };
    if (depth > GUARD_MAX_DEPTH) { flag_approval(st, 2, "nesting is too deep to read"); return; }
    if (has_fork_bomb(src)) flag_destructive(st, "fork bomb");
    LexResult lx; lex_script(src, &lx);
    for (size_t i = 0; i < lx.unknowns.len; i++) flag_approval(st, 2, "%s", lx.unknowns.items[i]);
    for (size_t i = 0; i < lx.inner.len; i++) analyze_script(lx.inner.items[i], st, depth + 1);
    for (size_t i = 0; i < lx.n_cmds; i++) {
        LexCmd *c = &lx.cmds[i];
        for (size_t r = 0; r < c->redirects.len; r++) {
            for (size_t d = 0; RAW_DEVS[d]; d++) if (strncmp(c->redirects.items[r], RAW_DEVS[d], strlen(RAW_DEVS[d])) == 0) {
                flag_destructive(st, "writes to a raw device (%s)", c->redirects.items[r]); break;
            }
        }
        analyze_simple(c->words.items, c->words.len, c, st, depth);
    }
    lex_result_free(&lx);
}

void shell_analyze(const char *cmd, ShellAnalysis *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!cmd) return;
    for (const char *p = cmd; *p; p++) {
        if (!isspace((unsigned char)*p)) { AnalysisState st = { out, 0 }; analyze_script(cmd, &st, 0); return; }
    }
}

/* ---------- Permission Rule Matcher ---------- */

static bool tool_name_matches(const char *rule_name_lower, const char *tool_lower) {
    static const struct { const char *canon, *aliases; } tbl[] = {
        { "bash", "bash shell run_command exec" },     { "read", "read read_file view cat" },
        { "write", "write write_file create create_file" },
        { "edit", "edit apply_patch str_replace multi_edit edit_file multiedit patch" },
        { "webfetch", "web_fetch fetch webfetch" },    { "websearch", "web_search websearch" },
        { "grep", "grep search" },                     { "glob", "glob find_files ls list" },
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (strcmp(rule_name_lower, tbl[i].canon) == 0) return in_words(tool_lower, tbl[i].aliases);
    }
    return strcmp(rule_name_lower, tool_lower) == 0;
}

static bool shell_spec_matches(const char *spec, const char *c) {
    size_t slen = strlen(spec);
    if (slen >= 2 && strcmp(spec + slen - 2, ":*") == 0) {
        size_t plen = slen - 2;
        return (strlen(c) == plen && strncmp(c, spec, plen) == 0) || (strncmp(c, spec, plen) == 0 && c[plen] == ' ');
    }
    return strchr(spec, '*') ? glob_match(spec, c) : (strcmp(c, spec) == 0);
}

static void collect_all_commands(const char *cmd, int depth, StrVec *cmds) {
    LexResult lx; lex_script(cmd, &lx);
    for (size_t i = 0; i < lx.n_cmds; i++) {
        char *joined = join_words_replace_dyn(lx.cmds[i].words.items, lx.cmds[i].words.len, NULL);
        sv_push(cmds, joined); free(joined);
    }
    if (depth < 8) for (size_t i = 0; i < lx.inner.len; i++) collect_all_commands(lx.inner.items[i], depth + 1, cmds);
    lex_result_free(&lx);
}

static void resolve_against_cwd(const char *cwd, const char *p, char *out, size_t cap) {
    size_t i = 0;
    while (isalpha((unsigned char)p[i])) i++;
    if (i > 0 && strncmp(p + i, "://", 3) == 0) { snprintf(out, cap, "%s", p); return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char joined[PATH_MAX * 2]; snprintf(joined, sizeof(joined), "%s/%s", (cwd && cwd[0]) ? cwd : "/", p);
    normalize_lexical_path(joined, out, cap);
}

static bool path_spec_matches(const char *spec, const char *arg, const char *cwd) {
    if ((!arg || !arg[0]) && spec[0]) return false;
    char abs_arg[PATH_MAX], pat[PATH_MAX];
    resolve_against_cwd(cwd, arg ? arg : "", abs_arg, sizeof(abs_arg));
    resolve_against_cwd(cwd, (strncmp(spec, "./", 2) == 0) ? spec + 2 : spec, pat, sizeof(pat));
    if (glob_match(pat, abs_arg) || strcmp(abs_arg, pat) == 0) return true;
    size_t plen = strlen(pat), dlen = (plen >= 3 && strcmp(pat + plen - 3, "/**") == 0) ? plen - 3 : plen;
    return dlen > 0 && strncmp(abs_arg, pat, dlen) == 0 && abs_arg[dlen] == '/';
}

static bool matches_tool_rule_impl(const char *rule, const char *tool, const char *arg,
                                   const char *cwd, bool recurse_shell) {
    if (!rule || !tool) return false;
    while (isspace((unsigned char)*rule)) rule++;
    if (!is_ident_start(*rule)) return false;

    const char *p = rule;
    while (is_word_ch(*p) || *p == '-') p++;
    size_t nlen = (size_t)(p - rule), tlen = strlen(tool);
    char rule_name[128], tool_lower[128];
    if (nlen >= sizeof(rule_name) || tlen >= sizeof(tool_lower)) return false;
    for (size_t i = 0; i < nlen; i++) rule_name[i] = (char)tolower((unsigned char)rule[i]);
    rule_name[nlen] = '\0';
    for (size_t i = 0; i <= tlen; i++) tool_lower[i] = (char)tolower((unsigned char)tool[i]);
    if (!tool_name_matches(rule_name, tool_lower)) return false;

    while (isspace((unsigned char)*p)) p++;
    if (*p == '\0') return true;
    if (*p++ != '(') return false;
    const char *end = rule + strlen(rule);
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (end <= p || end[-1] != ')') return false;
    for (end--; p < end && isspace((unsigned char)*p); p++) {}
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (p == end || (end - p == 1 && *p == '*')) return true;

    size_t slen = (size_t)(end - p);
    char *spec = (char *)malloc(slen + 1);
    if (!spec) abort();
    memcpy(spec, p, slen); spec[slen] = '\0';

    bool ok = false;
    if (strcmp(rule_name, "bash") == 0) {
        char *cmd = bs_strdup(arg ? arg : ""); trim_ascii(cmd);
        if (!(ok = shell_spec_matches(spec, cmd)) && recurse_shell) {
            StrVec cmds = { 0 }; collect_all_commands(cmd, 0, &cmds);
            for (size_t i = 0; i < cmds.len && !ok; i++) ok = shell_spec_matches(spec, cmds.items[i]);
            sv_free(&cmds);
        }
        free(cmd);
    } else ok = path_spec_matches(spec, arg, cwd);
    free(spec);
    return ok;
}

bool matches_tool_rule(const char *rule, const char *tool, const char *arg, const char *cwd) {
    return matches_tool_rule_impl(rule, tool, arg, cwd, true);
}

bool match_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd) {
    if (!rules || n_rules == 0) return false;
    for (size_t i = 0; i < n_rules; i++) if (rules[i] && matches_tool_rule(rules[i], tool, arg, cwd)) return true;
    return false;
}

bool match_allow_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd) {
    if (!rules || n_rules == 0 || !tool) return false;
    char tl[128];
    size_t tlen = strlen(tool);
    if (tlen >= sizeof(tl)) return false;
    for (size_t i = 0; i <= tlen; i++) tl[i] = (char)tolower((unsigned char)tool[i]);
    if (!tool_name_matches("bash", tl)) return match_rule_list(rules, n_rules, tool, arg, cwd);

    char *cmd = bs_strdup(arg ? arg : "");
    trim_ascii(cmd);
    StrVec cmds = { 0 };
    collect_all_commands(cmd, 0, &cmds);
    free(cmd);
    if (cmds.len == 0) {
        sv_free(&cmds);
        return match_rule_list(rules, n_rules, tool, arg, cwd);
    }
    bool all_ok = true;
    for (size_t i = 0; i < cmds.len && all_ok; i++) {
        bool one_ok = false;
        for (size_t r = 0; r < n_rules && !one_ok; r++) {
            if (rules[r] && matches_tool_rule_impl(rules[r], tool, cmds.items[i], cwd, false)) one_ok = true;
        }
        if (!one_ok) all_ok = false;
    }
    sv_free(&cmds);
    return all_ok;
}
