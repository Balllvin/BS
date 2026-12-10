#include "md_int.h"

/* ---------- Block Detection ---------- */

static bool parse_fence_open(const char *s, size_t len, char *fence_ch, size_t *fence_len,
                             const char **lang_out, size_t *lang_len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len) return false;
    char ch = s[sp];
    if (ch != '`' && ch != '~') return false;
    size_t run = md_count_char_run(s, len, sp, ch);
    if (run < 3) return false;

    size_t rest = sp + run;
    if (ch == '`') {
        for (size_t k = rest; k < len; k++) {
            if (s[k] == '`') return false;
        }
    }
    size_t ls = md_skip_spaces(s, len, rest);
    size_t le = len;
    while (le > ls && s[le - 1] == ' ') le--;
    *fence_ch = ch;
    *fence_len = run;
    *lang_out = s + ls;
    *lang_len = le - ls;
    return true;
}

static bool is_fence_close(const char *s, size_t len, char fence_ch, size_t fence_len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len || s[sp] != fence_ch) return false;
    size_t run = md_count_char_run(s, len, sp, fence_ch);
    if (run < fence_len) return false;
    return md_skip_spaces(s, len, sp + run) == len;
}

static bool is_horizontal_rule(const char *s, size_t len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len) return false;
    char ch = s[sp];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    size_t cnt = 0;
    for (size_t i = sp; i < len; i++) {
        if (s[i] == ch) cnt++;
        else if (s[i] != ' ') return false;
    }
    return cnt >= 3;
}

static bool parse_heading(const char *s, size_t len, int *level_out,
                          const char **text_out, size_t *text_len_out) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len || s[sp] != '#') return false;
    size_t lvl = md_count_char_run(s, len, sp, '#');
    if (lvl < 1 || lvl > 6) return false;
    size_t pos = sp + lvl;
    if (pos < len && s[pos] != ' ') return false;
    size_t ts = md_skip_spaces(s, len, pos);
    size_t te = len;
    while (te > ts && s[te - 1] == ' ') te--;
    if (te > ts && s[te - 1] == '#') {
        size_t k = te;
        while (k > ts && s[k - 1] == '#') k--;
        if (k == ts || s[k - 1] == ' ') {
            te = k;
            while (te > ts && s[te - 1] == ' ') te--;
        }
    }
    *level_out = (int)lvl;
    *text_out = s + ts;
    *text_len_out = te - ts;
    return true;
}

static bool parse_list_item(const char *s, size_t len, int *indent_out,
                            char *marker_buf, size_t marker_cap,
                            const char **body_out, size_t *body_len_out) {
    size_t ind = md_skip_spaces(s, len, 0);
    if (ind >= len) return false;
    size_t body_start = 0;
    if ((s[ind] == '-' || s[ind] == '*' || s[ind] == '+') &&
        ind + 1 < len && s[ind + 1] == ' ') {
        snprintf(marker_buf, marker_cap, "\xe2\x80\xa2 ");
        body_start = ind + 2;
    } else if (isdigit((unsigned char)s[ind])) {
        size_t d = ind;
        while (d < len && isdigit((unsigned char)s[d]) && (d - ind) < 9) d++;
        if (d > ind && d + 1 < len && (s[d] == '.' || s[d] == ')') && s[d + 1] == ' ') {
            snprintf(marker_buf, marker_cap, "%.*s%c ", (int)(d - ind), s + ind, s[d]);
            body_start = d + 2;
        } else {
            return false;
        }
    } else {
        return false;
    }

    *indent_out = (int)ind;
    size_t bs = md_skip_spaces(s, len, body_start);
    *body_out = s + bs;
    *body_len_out = len - bs;
    return true;
}

static size_t strip_blockquotes(const char *s, size_t len, int *qdepth_out) {
    size_t pos = 0;
    int qd = 0;
    while (qd < 8) {
        size_t sp = md_skip_spaces(s, len, pos);
        if (sp - pos > 3 || sp >= len || s[sp] != '>') break;
        qd++;
        pos = sp + 1;
        if (pos < len && s[pos] == ' ') pos++;
    }
    *qdepth_out = qd;
    return pos;
}

/* ---------- Markdown Tables ---------- */

typedef struct {
    char **cells;
    size_t n_cells;
    bool is_sep;
} TableRow;

static bool looks_like_table_line(const char *s, size_t len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp >= len || s[sp] != '|') return false;
    size_t pipes = 0;
    for (size_t i = sp; i < len; i++) {
        if (s[i] == '|' && (i == 0 || s[i - 1] != '\\')) pipes++;
    }
    return pipes >= 2;
}

static bool is_table_sep_cell(const char *c, size_t len, MdColAlign *align_out) {
    if (len == 0) return false;
    size_t i = 0;
    bool left_col = false, right_col = false;
    if (c[i] == ':') { left_col = true; i++; }
    size_t dashes = 0;
    while (i < len && c[i] == '-') { dashes++; i++; }
    if (i < len && c[i] == ':') { right_col = true; i++; }
    if (i != len || dashes == 0) return false;
    if (align_out) {
        *align_out = (left_col && right_col) ? MD_ALIGN_CENTER
                   : right_col ? MD_ALIGN_RIGHT
                   : MD_ALIGN_LEFT;
    }
    return true;
}

static TableRow parse_table_row(const char *s, size_t len, MdColAlign *aligns, size_t max_aligns) {
    TableRow row = {0};
    size_t start = md_skip_spaces(s, len, 0);
    size_t end = len;
    while (end > start && s[end - 1] == ' ') end--;
    if (start < end && s[start] == '|') start++;
    if (end > start && s[end - 1] == '|' && (end < 2 || s[end - 2] != '\\')) end--;

    size_t cap = 4;
    row.cells = (char **)malloc(cap * sizeof(char *));
    if (!row.cells) abort();

    size_t cell_s = start;
    for (size_t i = start; i <= end; i++) {
        bool at_bar = (i == end);
        if (!at_bar && s[i] == '`') {
            size_t tn = md_count_char_run(s, end, i, '`');
            size_t after = md_find_code_span_end(s, end, i, tn, NULL);
            i = (after > i) ? after - 1 : i;
            continue;
        }
        if (!at_bar && s[i] == '\\' && i + 1 < end) { i++; continue; }
        if (!at_bar && s[i] == '|') at_bar = true;

        if (at_bar) {
            size_t cs = md_skip_spaces(s, i, cell_s);
            size_t ce = i;
            while (ce > cs && s[ce - 1] == ' ') ce--;
            if (row.n_cells == cap) {
                cap *= 2;
                row.cells = (char **)realloc(row.cells, cap * sizeof(char *));
                if (!row.cells) abort();
            }
            row.cells[row.n_cells++] = md_xstrndup(s + cs, ce - cs);
            cell_s = i + 1;
        }
    }

    row.is_sep = (row.n_cells > 0);
    for (size_t c = 0; c < row.n_cells; c++) {
        MdColAlign al = MD_ALIGN_LEFT;
        if (!is_table_sep_cell(row.cells[c], strlen(row.cells[c]), &al)) {
            row.is_sep = false;
            break;
        }
        if (aligns && c < max_aligns) aligns[c] = al;
    }
    return row;
}

static void table_row_free(TableRow *r) {
    for (size_t i = 0; i < r->n_cells; i++) free(r->cells[i]);
    free(r->cells);
    *r = (TableRow){0};
}

static void render_table(MdLines *out, const MdRenderCfg *cfg,
                         const char *const *raw_lines, size_t n_rows) {
    TableRow *rows = (TableRow *)calloc(n_rows, sizeof(TableRow));
    if (!rows) abort();
    MdColAlign aligns[32];
    for (size_t i = 0; i < 32; i++) aligns[i] = MD_ALIGN_LEFT;

    size_t n_cols = 0;
    for (size_t r = 0; r < n_rows; r++) {
        rows[r] = parse_table_row(raw_lines[r], strlen(raw_lines[r]), aligns, 32);
        if (rows[r].n_cells > n_cols) n_cols = rows[r].n_cells;
    }
    if (n_cols == 0) {
        for (size_t r = 0; r < n_rows; r++) table_row_free(&rows[r]);
        free(rows);
        return;
    }

    bool has_header = (n_rows >= 2 && rows[1].is_sep);
    MdSpanVec *parsed = (MdSpanVec *)calloc(n_rows * n_cols, sizeof(MdSpanVec));
    int *nat_w = (int *)calloc(n_cols, sizeof(int));
    int *col_w = (int *)calloc(n_cols, sizeof(int));
    if (!parsed || !nat_w || !col_w) abort();

    for (size_t c = 0; c < n_cols; c++) nat_w[c] = 1;
    for (size_t r = 0; r < n_rows; r++) {
        if (rows[r].is_sep) continue;
        MdStyle st = {
            (r == 0 && has_header) ? C_TEAL : cfg->base_fg,
            0, false,
            (r == 0 && has_header) ? true : cfg->base_bold,
            false, false, false
        };
        for (size_t c = 0; c < n_cols; c++) {
            MdSpanVec *sv = &parsed[r * n_cols + c];
            md_spanvec_init(sv);
            if (c < rows[r].n_cells && rows[r].cells[c][0]) {
                md_parse_inline(rows[r].cells[c], strlen(rows[r].cells[c]), st, sv);
                int w = md_spanvec_cols(sv);
                if (w > nat_w[c]) nat_w[c] = w;
            }
        }
    }

    int avail = cfg->width - md_prefix_cols(out, cfg, NULL);
    if (avail < 8) avail = 8;
    md_table_fit_widths(nat_w, n_cols, avail, col_w);

    MdStyle sep_st = { C_GUTTER, 0, false, false, false, false, false };
    MdStyle pad_st = { cfg->base_fg, 0, false, false, false, false, false };
    for (size_t r = 0; r < n_rows; r++) {
        if (rows[r].is_sep) {
            md_table_emit_sep(out, cfg, col_w, n_cols, sep_st);
        } else {
            md_table_emit_row(out, cfg, &parsed[r * n_cols], aligns, col_w, n_cols, sep_st, pad_st);
        }
    }

    for (size_t i = 0; i < n_rows * n_cols; i++) md_spanvec_free(&parsed[i]);
    free(parsed);
    free(nat_w);
    free(col_w);
    for (size_t r = 0; r < n_rows; r++) table_row_free(&rows[r]);
    free(rows);
}

/* ---------- Block Rendering ---------- */

static void render_fence_border(MdLines *out, const MdRenderCfg *cfg, const char *glyph,
                                const char *lang, size_t lang_len) {
    MdSpanVec sv;
    md_spanvec_init(&sv);
    MdStyle st = { C_COMMENT, 0, false, false, false, false, false };
    md_spanvec_puts(&sv, glyph, st);
    if (lang && lang_len > 0) {
        md_spanvec_puts(&sv, " ", st);
        md_spanvec_push(&sv, lang, lang_len, st);
    }
    md_emit_wrapped(out, cfg, NULL, NULL, &sv, cfg->base_bg, cfg->has_base_bg);
    md_spanvec_free(&sv);
}

static void render_hr(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *q_pfx) {
    int avail = cfg->width - md_prefix_cols(out, cfg, q_pfx);
    if (avail < 8) avail = 8;

    Buf hr;
    buf_init(&hr);
    for (int i = 0; i < avail; i++) buf_puts(&hr, "\xe2\x94\x80");
    MdSpanVec sv;
    md_spanvec_init(&sv);
    MdStyle st = { C_GUTTER, 0, false, false, false, false, false };
    if (hr.data && hr.len > 0) md_spanvec_push(&sv, hr.data, hr.len, st);
    md_emit_wrapped(out, cfg, q_pfx, q_pfx, &sv, cfg->base_bg, cfg->has_base_bg);
    md_spanvec_free(&sv);
    buf_free(&hr);
}

static void build_quote_prefix(int qdepth, MdSpanVec *out) {
    md_spanvec_init(out);
    for (int k = 0; k < qdepth; k++) {
        MdStyle qst = { (k == 0) ? C_TEAL : C_COMMENT, 0, false, false, false, false, false };
        md_spanvec_puts(out, "\xe2\x94\x82 ", qst);
    }
}

static void emit_inline_line(MdLines *out, const MdRenderCfg *cfg,
                             const MdSpanVec *pf, const MdSpanVec *pc,
                             const char *s, size_t len, MdStyle st) {
    MdSpanVec content;
    md_spanvec_init(&content);
    md_parse_inline(s, len, st, &content);
    md_emit_wrapped(out, cfg, pf, pc, &content, cfg->base_bg, cfg->has_base_bg);
    md_spanvec_free(&content);
}

static void render_logical_line(MdLines *out, const MdRenderCfg *cfg, const char *s, size_t len) {
    int qdepth = 0;
    size_t body_off = strip_blockquotes(s, len, &qdepth);
    const char *line = s + body_off;
    size_t llen = len - body_off;

    MdSpanVec q_pfx;
    build_quote_prefix(qdepth, &q_pfx);
    const MdSpanVec *qp = (qdepth > 0) ? &q_pfx : NULL;

    if (md_skip_spaces(line, llen, 0) == llen) {
        md_emit_wrapped(out, cfg, qp, qp, NULL, cfg->base_bg, cfg->has_base_bg);
        md_spanvec_free(&q_pfx);
        return;
    }

    if (is_horizontal_rule(line, llen)) {
        render_hr(out, cfg, qp);
        md_spanvec_free(&q_pfx);
        return;
    }

    int hlevel = 0;
    const char *htext = NULL;
    size_t hlen = 0;
    if (parse_heading(line, llen, &hlevel, &htext, &hlen)) {
        MdStyle hst = {
            (hlevel <= 2) ? C_TEAL : C_BLUE1,
            0, false, true, false, false, false
        };
        emit_inline_line(out, cfg, qp, qp, htext, hlen, hst);
        md_spanvec_free(&q_pfx);
        return;
    }

    MdStyle body_st = {
        qdepth > 0 ? C_FG_DARK : cfg->base_fg,
        0, false, cfg->base_bold, qdepth > 0, false, false
    };

    int indent = 0;
    char marker[32];
    const char *lbody = NULL;
    size_t lbody_len = 0;
    if (parse_list_item(line, llen, &indent, marker, sizeof(marker), &lbody, &lbody_len)) {
        int opcols = md_prefix_cols(out, cfg, &q_pfx);
        int mcols = (int)md_utf8_cols(marker, strlen(marker));
        int max_ind = cfg->width - opcols - mcols - 8;
        if (max_ind < 0) max_ind = 0;
        int vis_ind = indent > max_ind ? max_ind : indent;

        MdSpanVec pfx_first, pfx_cont;
        md_spanvec_init(&pfx_first);
        md_spanvec_init(&pfx_cont);
        for (size_t i = 0; i < q_pfx.len; i++) {
            md_spanvec_push(&pfx_first, q_pfx.items[i].text, q_pfx.items[i].len, q_pfx.items[i].st);
            md_spanvec_push(&pfx_cont, q_pfx.items[i].text, q_pfx.items[i].len, q_pfx.items[i].st);
        }

        MdStyle ind_st = { cfg->base_fg, 0, false, false, false, false, false };
        MdStyle mk_st = { C_TEAL, 0, false, false, false, false, false };
        for (int k = 0; k < vis_ind; k++) {
            md_spanvec_puts(&pfx_first, " ", ind_st);
            md_spanvec_puts(&pfx_cont, " ", ind_st);
        }
        md_spanvec_puts(&pfx_first, marker, mk_st);
        for (int k = 0; k < mcols; k++) md_spanvec_puts(&pfx_cont, " ", ind_st);

        emit_inline_line(out, cfg, &pfx_first, &pfx_cont, lbody, lbody_len, body_st);
        md_spanvec_free(&pfx_first);
        md_spanvec_free(&pfx_cont);
        md_spanvec_free(&q_pfx);
        return;
    }

    emit_inline_line(out, cfg, qp, qp, line, llen, body_st);
    md_spanvec_free(&q_pfx);
}

/* ---------- Public Entry Point ---------- */

void md_render(const char *text, int width,
               const char *first_prefix, const char *cont_prefix,
               int prefix_fg, int base_fg, int base_bg,
               bool has_base_bg, bool base_bold, MdLines *out) {
    if (!out) return;
    *out = (MdLines){0};

    MdRenderCfg cfg = {
        first_prefix ? first_prefix : "",
        cont_prefix ? cont_prefix : "",
        prefix_fg,
        base_fg,
        base_bg,
        has_base_bg,
        base_bold,
        width > 0 ? width : 80
    };

    const char *src = text ? text : "";
    if (*src == '\0') {
        md_emit_wrapped(out, &cfg, NULL, NULL, NULL, cfg.base_bg, cfg.has_base_bg);
        return;
    }

    /* Split and sanitize logical lines up front for clean multi-line table lookahead. */
    size_t n_lines = 0;
    char **lines = md_split_sanitized_lines(src, &n_lines);

    bool in_fence = false;
    char fence_ch = '`';
    size_t fence_len = 0;

    for (size_t i = 0; i < n_lines; i++) {
        const char *ln = lines[i];
        size_t llen = strlen(ln);

        if (in_fence) {
            if (is_fence_close(ln, llen, fence_ch, fence_len)) {
                render_fence_border(out, &cfg, "  \xe2\x95\xb0\xe2\x94\x80", NULL, 0);
                in_fence = false;
            } else {
                MdSpanVec code_sv, code_pfx;
                md_spanvec_init(&code_sv);
                md_spanvec_init(&code_pfx);
                MdStyle cst = { C_FG, 0, false, false, false, false, false };
                if (llen > 0) md_spanvec_push(&code_sv, ln, llen, cst);
                md_spanvec_puts(&code_pfx, "  ", cst);
                md_emit_wrapped(out, &cfg, &code_pfx, &code_pfx, &code_sv, C_BG_HL, true);
                md_spanvec_free(&code_pfx);
                md_spanvec_free(&code_sv);
            }
            continue;
        }

        const char *lang = NULL;
        size_t lang_len = 0;
        if (parse_fence_open(ln, llen, &fence_ch, &fence_len, &lang, &lang_len)) {
            render_fence_border(out, &cfg, "  \xe2\x95\xad\xe2\x94\x80", lang, lang_len);
            in_fence = true;
            continue;
        }

        if (looks_like_table_line(ln, llen)) {
            size_t t_end = i + 1;
            while (t_end < n_lines && looks_like_table_line(lines[t_end], strlen(lines[t_end]))) {
                t_end++;
            }
            render_table(out, &cfg, (const char *const *)(lines + i), t_end - i);
            i = t_end - 1;
            continue;
        }

        render_logical_line(out, &cfg, ln, llen);
    }

    for (size_t i = 0; i < n_lines; i++) free(lines[i]);
    free(lines);
}
