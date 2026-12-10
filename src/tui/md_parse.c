#include "bs_agent.h"

/* ---------- Inline Markdown Parser ---------- */

static bool is_md_punct(char c) { return strchr("!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~", c) != NULL; }
static bool is_ascii_word(unsigned char c) { return c < 0x80 && (isalnum(c) || c == '_'); }

size_t md_find_code_span_end(const char *s, size_t len, size_t pos, size_t n, size_t *inner_end_out) {
    for (size_t j = pos + n; j < len; ) {
        if (s[j] == '`') {
            size_t m = md_count_char_run(s, len, j, '`');
            if (m == n) { if (inner_end_out) *inner_end_out = j; return j + m; }
            j += m;
        } else j++;
    }
    return pos + n;
}

static bool can_open_delim(const char *s, size_t len, size_t i, char ch, size_t dlen) {
    if (i + dlen >= len || isspace((unsigned char)s[i + dlen])) return false;
    return !(ch == '_' && i > 0 && is_ascii_word((unsigned char)s[i - 1]));
}

static bool can_close_delim(const char *s, size_t len, size_t start, size_t j, char ch, size_t dlen) {
    if (j <= start || isspace((unsigned char)s[j - 1])) return false;
    return !(ch == '_' && j + dlen < len && is_ascii_word((unsigned char)s[j + dlen]));
}

static bool find_closing_delim(const char *s, size_t len, size_t start, char ch, size_t dlen, size_t *close_pos_out) {
    size_t j = start, fallback = 0; bool has_fallback = false;
    while (j < len) {
        if (s[j] == '\\' && j + 1 < len && is_md_punct(s[j + 1])) { j += 2; continue; }
        if (s[j] == '`') { j = md_find_code_span_end(s, len, j, md_count_char_run(s, len, j, '`'), NULL); continue; }
        if (s[j] == ch) {
            size_t run = md_count_char_run(s, len, j, ch);
            if (run == dlen && can_close_delim(s, len, start, j, ch, dlen)) { *close_pos_out = j; return true; }
            if (!has_fallback && run > dlen && (ch == '*' || ch == '_') &&
                can_close_delim(s, len, start, j + (run - dlen), ch, dlen)) { has_fallback = true; fallback = j + (run - dlen); }
            j += run; continue;
        }
        j++;
    }
    if (has_fallback) { *close_pos_out = fallback; return true; }
    return false;
}

static bool find_link_end(const char *s, size_t len, size_t i, size_t *lbl_end_out, size_t *url_end_out) {
    size_t j = i + 1; int bdepth = 1;
    while (j < len && bdepth > 0) {
        if (s[j] == '\\' && j + 1 < len && is_md_punct(s[j + 1])) { j += 2; continue; }
        if (s[j] == '`') { j = md_find_code_span_end(s, len, j, md_count_char_run(s, len, j, '`'), NULL); continue; }
        if (s[j] == '[') bdepth++; else if (s[j] == ']' && --bdepth == 0) break;
        j++;
    }
    if (bdepth != 0 || j + 1 >= len || s[j + 1] != '(') return false;
    size_t k = j + 2; int pdepth = 1;
    while (k < len && pdepth > 0) {
        if (s[k] == '\\' && k + 1 < len && is_md_punct(s[k + 1])) { k += 2; continue; }
        if (s[k] == '(') pdepth++; else if (s[k] == ')' && --pdepth == 0) break;
        k++;
    }
    if (pdepth != 0) return false;
    *lbl_end_out = j; *url_end_out = k;
    return true;
}

void md_parse_inline(const char *s, size_t len, MdStyle st, MdSpanVec *out) {
    static const uint8_t MD_SP[256] = { ['\\']=1, ['`']=1, ['*']=1, ['_']=1, ['~']=1, ['[']=1 };
    size_t i = 0, lit_start = 0;
    while (i < len) {
        while (i < len && !MD_SP[(unsigned char)s[i]]) i++;
        if (i >= len) break;
        char c = s[i];
        if (c == '\\' && i + 1 < len && is_md_punct(s[i + 1])) {
            md_spanvec_push(out, s + lit_start, i - lit_start, st);
            md_spanvec_push(out, s + i + 1, 1, st);
            i += 2; lit_start = i; continue;
        }
        if (c == '`') {
            size_t tn = md_count_char_run(s, len, i, '`'), cend = 0;
            size_t after = md_find_code_span_end(s, len, i, tn, &cend);
            if (cend > 0) {
                md_spanvec_push(out, s + lit_start, i - lit_start, st);
                const char *code = s + i + tn; size_t clen = cend - (i + tn);
                if (clen >= 2 && code[0] == ' ' && code[clen - 1] == ' ') {
                    bool all_sp = true;
                    for (size_t k = 0; k < clen; k++) if (code[k] != ' ') { all_sp = false; break; }
                    if (!all_sp) { code++; clen -= 2; }
                }
                MdStyle cst = st; cst.fg = C_CYAN; cst.bg = C_BG_HL; cst.has_bg = true; cst.italic = false;
                if (clen > 0) md_spanvec_push(out, code, clen, cst);
                i = after; lit_start = i; continue;
            }
            i += tn; continue;
        }
        if (c == '*' || c == '_') {
            size_t run = md_count_char_run(s, len, i, c), try_lens[3] = { run >= 3 ? 3 : run, 1, 2 };
            size_t n_try = run >= 3 ? 3 : (run == 2 ? 2 : 1);
            bool matched = false;
            for (size_t t = 0; t < n_try; t++) {
                size_t dl = try_lens[t], close_pos = 0;
                if (!can_open_delim(s, len, i, c, dl)) continue;
                if (find_closing_delim(s, len, i + dl, c, dl, &close_pos)) {
                    md_spanvec_push(out, s + lit_start, i - lit_start, st);
                    MdStyle nst = st;
                    if (dl == 3) { nst.bold = true; nst.italic = true; }
                    else if (dl == 2) nst.bold = true;
                    else nst.italic = true;
                    md_parse_inline(s + i + dl, close_pos - (i + dl), nst, out);
                    i = close_pos + dl; lit_start = i; matched = true; break;
                }
            }
            if (!matched) i += run;
            continue;
        }
        if (c == '~') {
            size_t run = md_count_char_run(s, len, i, '~'), close_pos = 0;
            if (run == 2 && can_open_delim(s, len, i, '~', 2) &&
                find_closing_delim(s, len, i + 2, '~', 2, &close_pos)) {
                md_spanvec_push(out, s + lit_start, i - lit_start, st);
                MdStyle nst = st; nst.strike = true;
                md_parse_inline(s + i + 2, close_pos - (i + 2), nst, out);
                i = close_pos + 2; lit_start = i; continue;
            }
            i += run; continue;
        }
        if (c == '[') {
            size_t lbl_end = 0, url_end = 0;
            if (find_link_end(s, len, i, &lbl_end, &url_end)) {
                md_spanvec_push(out, s + lit_start, i - lit_start, st);
                const char *lbl = s + i + 1, *url = s + lbl_end + 2;
                size_t lbl_len = lbl_end - (i + 1), url_len = url_end - (lbl_end + 2);
                MdStyle lst = st; lst.fg = C_TEAL; lst.underline = true;
                md_parse_inline(lbl, lbl_len, lst, out);
                if (url_len > 0 && !(url_len == lbl_len && memcmp(lbl, url, lbl_len) == 0)) {
                    MdStyle ust = st; ust.fg = C_COMMENT; ust.underline = false;
                    md_spanvec_puts(out, " (", ust); md_spanvec_push(out, url, url_len, ust); md_spanvec_puts(out, ")", ust);
                }
                i = url_end + 1; lit_start = i; continue;
            }
        }
        i++;
    }
    md_spanvec_push(out, s + lit_start, len - lit_start, st);
}

/* ---------- Block Detection ---------- */

static int prefix_cols(const MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_pfx) {
    const char *opfx = (out->len == 0) ? cfg->outer_first : cfg->outer_cont;
    return (opfx ? (int)md_utf8_cols(opfx, strlen(opfx)) : 0) + (inner_pfx ? md_spanvec_cols(inner_pfx) : 0);
}

static bool parse_fence_open(const char *s, size_t len, char *fence_ch, size_t *fence_len,
                             const char **lang_out, size_t *lang_len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len) return false;
    char ch = s[sp];
    if (ch != '`' && ch != '~') return false;
    size_t run = md_count_char_run(s, len, sp, ch);
    if (run < 3) return false;
    size_t rest = sp + run;
    if (ch == '`') for (size_t k = rest; k < len; k++) if (s[k] == '`') return false;
    size_t ls = md_skip_spaces(s, len, rest), le = len;
    while (le > ls && s[le - 1] == ' ') le--;
    *fence_ch = ch; *fence_len = run; *lang_out = s + ls; *lang_len = le - ls;
    return true;
}

static bool is_fence_close(const char *s, size_t len, char fence_ch, size_t fence_len) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len || s[sp] != fence_ch) return false;
    size_t run = md_count_char_run(s, len, sp, fence_ch);
    return run >= fence_len && md_skip_spaces(s, len, sp + run) == len;
}

static bool is_horizontal_rule(const char *s, size_t len) {
    size_t sp = md_skip_spaces(s, len, 0), cnt = 0;
    if (sp > 3 || sp >= len) return false;
    char ch = s[sp];
    if (ch != '-' && ch != '*' && ch != '_') return false;
    for (size_t i = sp; i < len; i++) { if (s[i] == ch) cnt++; else if (s[i] != ' ') return false; }
    return cnt >= 3;
}

static bool parse_heading(const char *s, size_t len, int *level_out, const char **text_out, size_t *text_len_out) {
    size_t sp = md_skip_spaces(s, len, 0);
    if (sp > 3 || sp >= len || s[sp] != '#') return false;
    size_t lvl = md_count_char_run(s, len, sp, '#'), pos = sp + lvl;
    if (lvl < 1 || lvl > 6 || (pos < len && s[pos] != ' ')) return false;
    size_t ts = md_skip_spaces(s, len, pos), te = len;
    while (te > ts && s[te - 1] == ' ') te--;
    if (te > ts && s[te - 1] == '#') {
        size_t k = te;
        while (k > ts && s[k - 1] == '#') k--;
        if (k == ts || s[k - 1] == ' ') { te = k; while (te > ts && s[te - 1] == ' ') te--; }
    }
    *level_out = (int)lvl; *text_out = s + ts; *text_len_out = te - ts;
    return true;
}

static bool parse_list_item(const char *s, size_t len, int *indent_out, char *marker_buf,
                            size_t marker_cap, const char **body_out, size_t *body_len_out) {
    size_t ind = md_skip_spaces(s, len, 0), body_start = 0;
    if (ind >= len) return false;
    if ((s[ind] == '-' || s[ind] == '*' || s[ind] == '+') && ind + 1 < len && s[ind + 1] == ' ') {
        snprintf(marker_buf, marker_cap, "\xe2\x80\xa2 "); body_start = ind + 2;
    } else if (isdigit((unsigned char)s[ind])) {
        size_t d = ind;
        while (d < len && isdigit((unsigned char)s[d]) && (d - ind) < 9) d++;
        if (d > ind && d + 1 < len && (s[d] == '.' || s[d] == ')') && s[d + 1] == ' ') {
            snprintf(marker_buf, marker_cap, "%.*s%c ", (int)(d - ind), s + ind, s[d]); body_start = d + 2;
        } else return false;
    } else return false;
    *indent_out = (int)ind;
    size_t bs = md_skip_spaces(s, len, body_start);
    *body_out = s + bs; *body_len_out = len - bs;
    return true;
}

static size_t strip_blockquotes(const char *s, size_t len, int *qdepth_out) {
    size_t pos = 0; int qd = 0;
    while (qd < 8) {
        size_t sp = md_skip_spaces(s, len, pos);
        if (sp - pos > 3 || sp >= len || s[sp] != '>') break;
        qd++; pos = sp + 1;
        if (pos < len && s[pos] == ' ') pos++;
    }
    *qdepth_out = qd;
    return pos;
}

/* ---------- Markdown Tables ---------- */

typedef struct { const char *ptr; size_t len; } MdSlice;
typedef struct { MdSlice stack_cells[16]; MdSlice *cells; size_t n_cells; bool is_sep; } TableRow;

static bool looks_like_table_line(const char *s, size_t len) {
    size_t sp = md_skip_spaces(s, len, 0), pipes = 0;
    if (sp >= len || s[sp] != '|') return false;
    for (size_t i = sp; i < len; i++) if (s[i] == '|' && (i == 0 || s[i - 1] != '\\')) pipes++;
    return pipes >= 2;
}

static bool is_table_sep_cell(const char *c, size_t len, MdColAlign *align_out) {
    if (len == 0) return false;
    size_t i = 0, dashes = 0; bool left_col = false, right_col = false;
    if (c[i] == ':') { left_col = true; i++; }
    while (i < len && c[i] == '-') { dashes++; i++; }
    if (i < len && c[i] == ':') { right_col = true; i++; }
    if (i != len || dashes == 0) return false;
    if (align_out) *align_out = (left_col && right_col) ? MD_ALIGN_CENTER : right_col ? MD_ALIGN_RIGHT : MD_ALIGN_LEFT;
    return true;
}

static void parse_table_row(const char *s, size_t len, MdColAlign *aligns, size_t max_aligns, TableRow *row) {
    memset(row, 0, sizeof(*row));
    row->cells = row->stack_cells;
    size_t start = md_skip_spaces(s, len, 0), end = len;
    while (end > start && s[end - 1] == ' ') end--;
    if (start < end && s[start] == '|') start++;
    if (end > start && s[end - 1] == '|' && (end < 2 || s[end - 2] != '\\')) end--;
    size_t cap = 16, cell_s = start;
    for (size_t i = start; i <= end; i++) {
        bool at_bar = (i == end);
        if (!at_bar && s[i] == '`') {
            size_t after = md_find_code_span_end(s, end, i, md_count_char_run(s, end, i, '`'), NULL);
            i = (after > i) ? after - 1 : i; continue;
        }
        if (!at_bar && s[i] == '\\' && i + 1 < end) { i++; continue; }
        if (!at_bar && s[i] == '|') at_bar = true;
        if (at_bar) {
            size_t cs = md_skip_spaces(s, i, cell_s), ce = i;
            while (ce > cs && s[ce - 1] == ' ') ce--;
            if (row->n_cells == cap) {
                size_t ncap = cap * 2;
                MdSlice *nc = (row->cells == row->stack_cells) ? (MdSlice *)malloc(ncap * sizeof(MdSlice)) : (MdSlice *)realloc(row->cells, ncap * sizeof(MdSlice));
                if (!nc) abort();
                if (row->cells == row->stack_cells) memcpy(nc, row->stack_cells, row->n_cells * sizeof(MdSlice));
                row->cells = nc; cap = ncap;
            }
            row->cells[row->n_cells++] = (MdSlice){ s + cs, ce - cs };
            cell_s = i + 1;
        }
    }
    row->is_sep = (row->n_cells > 0);
    for (size_t c = 0; c < row->n_cells; c++) {
        MdColAlign al = MD_ALIGN_LEFT;
        if (!is_table_sep_cell(row->cells[c].ptr, row->cells[c].len, &al)) { row->is_sep = false; break; }
        if (aligns && c < max_aligns) aligns[c] = al;
    }
}

static bool line_needs_sanitize(const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) if ((unsigned char)s[i] < 0x20 || s[i] == '\x1b') return true;
    return false;
}

static void render_table(MdLines *out, const MdRenderCfg *cfg, const MdSlice *raw_lines, size_t n_rows) {
    TableRow stack_rows[16];
    TableRow *rows = (n_rows <= 16) ? stack_rows : (TableRow *)calloc(n_rows, sizeof(TableRow));
    if (!rows) abort();
    if (n_rows <= 16) memset(rows, 0, n_rows * sizeof(TableRow));
    MdColAlign aligns[32] = {0}; size_t n_cols = 0;
    for (size_t r = 0; r < n_rows; r++) { parse_table_row(raw_lines[r].ptr, raw_lines[r].len, aligns, 32, &rows[r]); if (rows[r].n_cells > n_cols) n_cols = rows[r].n_cells; }
    if (n_cols == 0) {
        for (size_t r = 0; r < n_rows; r++) if (rows[r].cells != rows[r].stack_cells) free(rows[r].cells);
        if (rows != stack_rows) free(rows); return;
    }
    bool has_header = (n_rows >= 2 && rows[1].is_sep);
    MdSpanVec stack_parsed[64]; int stack_nat[32], stack_col[32]; size_t total_cells = n_rows * n_cols;
    MdSpanVec *parsed = (total_cells <= 64) ? stack_parsed : (MdSpanVec *)calloc(total_cells, sizeof(MdSpanVec));
    int *nat_w = (n_cols <= 32) ? stack_nat : (int *)calloc(n_cols, sizeof(int));
    int *col_w = (n_cols <= 32) ? stack_col : (int *)calloc(n_cols, sizeof(int));
    if (!parsed || !nat_w || !col_w) abort();
    if (total_cells <= 64) memset(parsed, 0, total_cells * sizeof(MdSpanVec));
    for (size_t c = 0; c < n_cols; c++) nat_w[c] = 1;
    for (size_t r = 0; r < n_rows; r++) {
        if (rows[r].is_sep) continue;
        MdStyle st = { (r == 0 && has_header) ? C_TEAL : cfg->base_fg, 0, false, (r == 0 && has_header) ? true : cfg->base_bold, false, false, false };
        for (size_t c = 0; c < n_cols; c++) {
            MdSpanVec *sv = &parsed[r * n_cols + c]; md_spanvec_init(sv);
            if (c < rows[r].n_cells && rows[r].cells[c].len > 0) {
                md_parse_inline(rows[r].cells[c].ptr, rows[r].cells[c].len, st, sv);
                int w = md_spanvec_cols(sv); if (w > nat_w[c]) nat_w[c] = w;
            }
        }
    }
    int avail = cfg->width - prefix_cols(out, cfg, NULL); if (avail < 8) avail = 8;
    md_table_fit_widths(nat_w, n_cols, avail, col_w);
    MdStyle sep_st = { C_GUTTER, 0, false, false, false, false, false }, pad_st = { cfg->base_fg, 0, false, false, false, false, false };
    for (size_t r = 0; r < n_rows; r++) {
        if (rows[r].is_sep) md_table_emit_sep(out, cfg, col_w, n_cols, sep_st);
        else md_table_emit_row(out, cfg, &parsed[r * n_cols], aligns, col_w, n_cols, sep_st, pad_st);
    }
    for (size_t i = 0; i < total_cells; i++) md_spanvec_free(&parsed[i]);
    if (parsed != stack_parsed) free(parsed); if (nat_w != stack_nat) free(nat_w); if (col_w != stack_col) free(col_w);
    for (size_t r = 0; r < n_rows; r++) if (rows[r].cells != rows[r].stack_cells) free(rows[r].cells);
    if (rows != stack_rows) free(rows);
}

/* ---------- Block Rendering ---------- */

static void render_fence_border(MdLines *out, const MdRenderCfg *cfg, const char *glyph, const char *lang, size_t lang_len) {
    MdStyle st = { C_COMMENT, 0, false, false, false, false, false };
    MdRawSpan items[3] = { { (char *)glyph, strlen(glyph), 0, st } }; size_t n = 1;
    if (lang && lang_len > 0) { items[n++] = (MdRawSpan){ " ", 1, 0, st }; items[n++] = (MdRawSpan){ (char *)lang, lang_len, 0, st }; }
    MdSpanVec sv = { items, n, 3 }; md_emit_wrapped(out, cfg, NULL, NULL, &sv, cfg->base_bg, cfg->has_base_bg);
}
static void render_hr(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *q_pfx) {
    int avail = cfg->width - prefix_cols(out, cfg, q_pfx); if (avail < 8) avail = 8;
    char sbuf[512]; size_t need = (size_t)avail * 3;
    char *hb = (need < sizeof(sbuf)) ? sbuf : (char *)malloc(need + 1); if (!hb) abort();
    for (int i = 0; i < avail; i++) memcpy(hb + (size_t)i * 3, "\xe2\x94\x80", 3);
    hb[need] = '\0';
    MdStyle st = { C_GUTTER, 0, false, false, false, false, false };
    MdRawSpan one = { hb, need, 0, st }; MdSpanVec sv = { &one, need > 0 ? 1 : 0, 1 };
    md_emit_wrapped(out, cfg, q_pfx, q_pfx, &sv, cfg->base_bg, cfg->has_base_bg);
    if (hb != sbuf) free(hb);
}
static void emit_inline_line(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *pf,
                             const MdSpanVec *pc, const char *s, size_t len, MdStyle st) {
    static const uint8_t MD_SP_CHK[256] = { ['\\']=1, ['`']=1, ['*']=1, ['_']=1, ['~']=1, ['[']=1 };
    bool has_md = false;
    for (size_t i = 0; i < len; i++) if (MD_SP_CHK[(unsigned char)s[i]]) { has_md = true; break; }
    if (!has_md) {
        MdRawSpan one = { (char *)s, len, 0, st }; MdSpanVec content = { &one, len > 0 ? 1 : 0, 1 };
        md_emit_wrapped(out, cfg, pf, pc, &content, cfg->base_bg, cfg->has_base_bg); return;
    }
    MdSpanVec content; md_spanvec_init(&content); md_parse_inline(s, len, st, &content);
    md_emit_wrapped(out, cfg, pf, pc, &content, cfg->base_bg, cfg->has_base_bg); md_spanvec_free(&content);
}
static void render_logical_line(MdLines *out, const MdRenderCfg *cfg, const char *s, size_t len) {
    int qdepth = 0; size_t body_off = (len > 0 && (s[0] == '>' || s[0] == ' ')) ? strip_blockquotes(s, len, &qdepth) : 0;
    const char *line = s + body_off; size_t llen = len - body_off;
    MdRawSpan q_items[8]; MdSpanVec q_pfx = { q_items, 0, 8 };
    for (int k = 0; k < qdepth; k++) { MdStyle qst = { (k == 0) ? C_TEAL : C_COMMENT, 0, false, false, false, false, false }; q_items[q_pfx.len++] = (MdRawSpan){ "\xe2\x94\x82 ", 4, 0, qst }; }
    const MdSpanVec *qp = (qdepth > 0) ? &q_pfx : NULL;
    if (md_skip_spaces(line, llen, 0) == llen) { md_emit_wrapped(out, cfg, qp, qp, NULL, cfg->base_bg, cfg->has_base_bg); return; }
    if (is_horizontal_rule(line, llen)) { render_hr(out, cfg, qp); return; }
    int hlevel = 0; const char *htext = NULL; size_t hlen = 0;
    if (parse_heading(line, llen, &hlevel, &htext, &hlen)) { MdStyle hst = { (hlevel <= 2) ? C_TEAL : C_BLUE1, 0, false, true, false, false, false }; emit_inline_line(out, cfg, qp, qp, htext, hlen, hst); return; }
    MdStyle body_st = { qdepth > 0 ? C_FG_DARK : cfg->base_fg, 0, false, cfg->base_bold, qdepth > 0, false, false };
    int indent = 0; char marker[32]; const char *lbody = NULL; size_t lbody_len = 0;
    if (parse_list_item(line, llen, &indent, marker, sizeof(marker), &lbody, &lbody_len)) {
        int opcols = prefix_cols(out, cfg, qp), mcols = (int)md_utf8_cols(marker, strlen(marker));
        int max_ind = cfg->width - opcols - mcols - 8, vis_ind = indent > (max_ind < 0 ? 0 : max_ind) ? (max_ind < 0 ? 0 : max_ind) : indent;
        MdRawSpan pf_items[10], pc_items[10]; MdSpanVec pfx_first = { pf_items, 0, 10 }, pfx_cont = { pc_items, 0, 10 };
        for (size_t i = 0; i < q_pfx.len; i++) { pf_items[pfx_first.len++] = q_items[i]; pc_items[pfx_cont.len++] = q_items[i]; }
        MdStyle ind_st = { cfg->base_fg, 0, false, false, false, false, false }, mk_st = { C_TEAL, 0, false, false, false, false, false };
        char spaces_buf[64], mspaces[32];
        if (vis_ind > 0 && vis_ind <= (int)sizeof(spaces_buf)) {
            memset(spaces_buf, ' ', (size_t)vis_ind);
            pf_items[pfx_first.len++] = (MdRawSpan){ spaces_buf, (size_t)vis_ind, 0, ind_st }; pc_items[pfx_cont.len++] = (MdRawSpan){ spaces_buf, (size_t)vis_ind, 0, ind_st };
        }
        pf_items[pfx_first.len++] = (MdRawSpan){ marker, strlen(marker), 0, mk_st };
        if (mcols > 0 && mcols <= (int)sizeof(mspaces)) { memset(mspaces, ' ', (size_t)mcols); pc_items[pfx_cont.len++] = (MdRawSpan){ mspaces, (size_t)mcols, 0, ind_st }; }
        emit_inline_line(out, cfg, &pfx_first, &pfx_cont, lbody, lbody_len, body_st); return;
    }
    emit_inline_line(out, cfg, qp, qp, line, llen, body_st);
}

void md_render(const char *text, int width, const char *first_prefix, const char *cont_prefix,
               int prefix_fg, int base_fg, int base_bg, bool has_base_bg, bool base_bold, MdLines *out) {
    if (!out) return;
    *out = (MdLines){0};
    MdRenderCfg cfg = {
        .outer_first = first_prefix ? first_prefix : "", .outer_cont = cont_prefix ? cont_prefix : "",
        .prefix_fg = prefix_fg, .base_fg = base_fg, .base_bg = base_bg,
        .width = width > 0 ? width : 80, .has_base_bg = has_base_bg, .base_bold = base_bold
    };
    const char *src = text ? text : "";
    if (*src == '\0') { md_emit_wrapped(out, &cfg, NULL, NULL, NULL, cfg.base_bg, cfg.has_base_bg); return; }

    size_t n_lines = 0, cap_lines = 32, n_own = 0, cap_own = 0;
    MdSlice stack_slices[32], *slices = stack_slices;
    char **own_ptrs = NULL; Buf tmp = {0}; bool tmp_init = false;
    const char *p = src;
    do {
        const char *nl = strchr(p, '\n'); size_t slen = nl ? (size_t)(nl - p) : strlen(p);
        if (n_lines == cap_lines) {
            size_t ncap = cap_lines * 2;
            MdSlice *ns = (slices == stack_slices) ? malloc(ncap * sizeof(MdSlice)) : realloc(slices, ncap * sizeof(MdSlice));
            if (!ns) abort();
            if (slices == stack_slices) memcpy(ns, stack_slices, n_lines * sizeof(MdSlice));
            slices = ns; cap_lines = ncap;
        }
        if (!line_needs_sanitize(p, slen)) {
            slices[n_lines++] = (MdSlice){ p, slen };
        } else {
            if (!tmp_init) { buf_init(&tmp); tmp_init = true; } else buf_clear(&tmp);
            for (size_t i = 0; i < slen; ) {
                unsigned char c = (unsigned char)p[i];
                if (c == '\x1b') {
                    i++;
                    if (i < slen && p[i] == '[') { for (i++; i < slen && !((unsigned char)p[i] >= '@' && (unsigned char)p[i] <= '~'); i++) {} if (i < slen) i++; }
                    else if (i < slen && p[i] == ']') { for (i++; i < slen; i++) { if (p[i] == '\x07') { i++; break; } if (p[i] == '\x1b' && i + 1 < slen && p[i + 1] == '\\') { i += 2; break; } } }
                } else if (c == '\t') { buf_puts(&tmp, "  "); i++; }
                else if (c < 0x20) { i++; }
                else { size_t nx = md_utf8_next(p, slen, i); buf_push(&tmp, p + i, nx - i); i = nx; }
            }
            if (!tmp.len) { slices[n_lines++] = (MdSlice){ "", 0 }; }
            else {
                char *cp = (char *)malloc(tmp.len + 1); if (!cp) abort();
                memcpy(cp, tmp.data, tmp.len); cp[tmp.len] = '\0';
                if (n_own == cap_own) { cap_own = cap_own ? cap_own * 2 : 8; own_ptrs = realloc(own_ptrs, cap_own * sizeof(char *)); if (!own_ptrs) abort(); }
                own_ptrs[n_own++] = cp; slices[n_lines++] = (MdSlice){ cp, tmp.len };
            }
        }
        p = nl ? nl + 1 : p + slen;
    } while (*p);
    if (tmp_init) buf_free(&tmp);
    out->cap = n_lines + 4;
    out->lines = (MdLine *)malloc(out->cap * sizeof(MdLine));
    if (!out->lines) abort();

    bool in_fence = false; char fence_ch = '`'; size_t fence_len = 0;
    for (size_t i = 0; i < n_lines; i++) {
        const char *ln = slices[i].ptr; size_t llen = slices[i].len;
        if (in_fence) {
            if (is_fence_close(ln, llen, fence_ch, fence_len)) { render_fence_border(out, &cfg, "  \xe2\x95\xb0\xe2\x94\x80", NULL, 0); in_fence = false; }
            else {
                MdStyle cst = { C_FG, 0, false, false, false, false, false };
                MdRawSpan one_c = { (char *)ln, llen, 0, cst }, one_p = { "  ", 2, 0, cst };
                MdSpanVec code_sv = { &one_c, llen > 0 ? 1 : 0, 1 }, code_pfx = { &one_p, 1, 1 };
                md_emit_wrapped(out, &cfg, &code_pfx, &code_pfx, &code_sv, C_BG_HL, true);
            }
            continue;
        }
        const char *lang = NULL; size_t lang_len = 0;
        if (parse_fence_open(ln, llen, &fence_ch, &fence_len, &lang, &lang_len)) {
            render_fence_border(out, &cfg, "  \xe2\x95\xad\xe2\x94\x80", lang, lang_len); in_fence = true; continue;
        }
        if (looks_like_table_line(ln, llen)) {
            size_t t_end = i + 1;
            while (t_end < n_lines && looks_like_table_line(slices[t_end].ptr, slices[t_end].len)) t_end++;
            render_table(out, &cfg, slices + i, t_end - i); i = t_end - 1; continue;
        }
        render_logical_line(out, &cfg, ln, llen);
    }
    for (size_t i = 0; i < n_own; i++) free(own_ptrs[i]);
    free(own_ptrs);
    if (slices != stack_slices) free(slices);
}
