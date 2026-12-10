#include "md_int.h"

/* ---------- UTF-8 & String Helpers (matching tui.c) ---------- */

size_t md_utf8_next(const char *s, size_t len, size_t i) {
    if (i >= len) return len;
    unsigned char c = (unsigned char)s[i];
    size_t a = (c < 0x80) ? 1
             : ((c & 0xE0) == 0xC0) ? 2
             : ((c & 0xF0) == 0xE0) ? 3
             : ((c & 0xF8) == 0xF0) ? 4
             : 1;
    if (i + a > len) return len;
    for (size_t k = 1; k < a; k++) {
        if (((unsigned char)s[i + k] & 0xC0) != 0x80) return i + 1;
    }
    return i + a;
}

size_t md_utf8_cols(const char *s, size_t len) {
    if (!s || len == 0) return 0;
    size_t cols = 0;
    for (size_t i = 0; i < len; i = md_utf8_next(s, len, i)) cols++;
    return cols;
}

char *md_xstrndup(const char *s, size_t len) {
    char *p = (char *)malloc(len + 1);
    if (!p) abort();
    if (len > 0 && s) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

size_t md_skip_spaces(const char *s, size_t len, size_t pos) {
    while (pos < len && s[pos] == ' ') pos++;
    return pos;
}

size_t md_count_char_run(const char *s, size_t len, size_t pos, char ch) {
    size_t n = 0;
    while (pos + n < len && s[pos + n] == ch) n++;
    return n;
}

void md_sanitize_line(const char *s, size_t len, Buf *out) {
    buf_clear(out);
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\x1b') {
            i++;
            if (i < len && s[i] == '[') {
                for (i++; i < len && !((unsigned char)s[i] >= '@' && (unsigned char)s[i] <= '~'); i++) {}
                if (i < len) i++;
            } else if (i < len && s[i] == ']') {
                for (i++; i < len; i++) {
                    if (s[i] == '\x07') { i++; break; }
                    if (s[i] == '\x1b' && i + 1 < len && s[i + 1] == '\\') { i += 2; break; }
                }
            }
        } else if (c == '\t') {
            buf_puts(out, "  ");
            i++;
        } else if (c < 0x20) {
            i++;
        } else {
            size_t nx = md_utf8_next(s, len, i);
            buf_push(out, s + i, nx - i);
            i = nx;
        }
    }
    if (!out->data) buf_push(out, "", 0);
}

char **md_split_sanitized_lines(const char *src, size_t *n_lines_out) {
    size_t n_lines = 0, cap_lines = 16;
    char **lines = (char **)malloc(cap_lines * sizeof(char *));
    if (!lines) abort();

    Buf san;
    buf_init(&san);
    const char *p = src;
    do {
        const char *nl = strchr(p, '\n');
        size_t slen = nl ? (size_t)(nl - p) : strlen(p);
        md_sanitize_line(p, slen, &san);
        if (n_lines == cap_lines) {
            cap_lines *= 2;
            lines = (char **)realloc(lines, cap_lines * sizeof(char *));
            if (!lines) abort();
        }
        lines[n_lines++] = md_xstrndup(san.data ? san.data : "", san.len);
        p = nl ? nl + 1 : p + slen;
    } while (*p);
    buf_free(&san);

    *n_lines_out = n_lines;
    return lines;
}

/* ---------- Styles & Span Vectors ---------- */

bool md_style_eq(const MdStyle *a, const MdStyle *b) {
    return a->fg == b->fg &&
           a->has_bg == b->has_bg &&
           (!a->has_bg || a->bg == b->bg) &&
           a->bold == b->bold &&
           a->italic == b->italic &&
           a->underline == b->underline &&
           a->strike == b->strike;
}

void md_spanvec_init(MdSpanVec *sv) {
    *sv = (MdSpanVec){0};
}

void md_spanvec_free(MdSpanVec *sv) {
    if (!sv) return;
    for (size_t i = 0; i < sv->len; i++) free(sv->items[i].text);
    free(sv->items);
    *sv = (MdSpanVec){0};
}

void md_spanvec_push(MdSpanVec *sv, const char *s, size_t len, MdStyle st) {
    if (!sv || !s || len == 0) return;
    if (sv->len > 0 && md_style_eq(&sv->items[sv->len - 1].st, &st)) {
        MdRawSpan *prev = &sv->items[sv->len - 1];
        char *p = (char *)realloc(prev->text, prev->len + len + 1);
        if (!p) abort();
        memcpy(p + prev->len, s, len);
        prev->len += len;
        p[prev->len] = '\0';
        prev->text = p;
        return;
    }
    if (sv->len == sv->cap) {
        sv->cap = sv->cap ? sv->cap * 2 : 8;
        sv->items = (MdRawSpan *)realloc(sv->items, sv->cap * sizeof(MdRawSpan));
        if (!sv->items) abort();
    }
    sv->items[sv->len++] = (MdRawSpan){ md_xstrndup(s, len), len, st };
}

void md_spanvec_puts(MdSpanVec *sv, const char *s, MdStyle st) {
    if (s && *s) md_spanvec_push(sv, s, strlen(s), st);
}

int md_spanvec_cols(const MdSpanVec *sv) {
    int cols = 0;
    for (size_t i = 0; i < sv->len; i++) {
        cols += (int)md_utf8_cols(sv->items[i].text, sv->items[i].len);
    }
    return cols;
}

void md_line_push_span(MdLine *ln, const char *s, size_t len, MdStyle st) {
    if (!ln || !s || len == 0) return;
    if (ln->n_spans > 0) {
        MdSpan *prev = &ln->spans[ln->n_spans - 1];
        MdStyle pst = { prev->fg, prev->bg, prev->has_bg, prev->bold, prev->italic, prev->underline, prev->strike };
        if (md_style_eq(&pst, &st)) {
            char *p = (char *)realloc(prev->text, prev->len + len + 1);
            if (!p) abort();
            memcpy(p + prev->len, s, len);
            prev->len += len;
            p[prev->len] = '\0';
            prev->text = p;
            return;
        }
    }
    if (ln->n_spans == ln->cap_spans) {
        ln->cap_spans = ln->cap_spans ? ln->cap_spans * 2 : 4;
        ln->spans = (MdSpan *)realloc(ln->spans, ln->cap_spans * sizeof(MdSpan));
        if (!ln->spans) abort();
    }
    ln->spans[ln->n_spans++] = (MdSpan){
        md_xstrndup(s, len), len,
        st.fg, st.bg, st.has_bg, st.bold, st.italic, st.underline, st.strike
    };
}

MdLine *md_lines_add(MdLines *ml, int line_bg, bool has_line_bg) {
    if (ml->len == ml->cap) {
        ml->cap = ml->cap ? ml->cap * 2 : 16;
        ml->lines = (MdLine *)realloc(ml->lines, ml->cap * sizeof(MdLine));
        if (!ml->lines) abort();
    }
    MdLine *ln = &ml->lines[ml->len++];
    *ln = (MdLine){ NULL, 0, 0, line_bg, has_line_bg };
    return ln;
}

void md_lines_free(MdLines *ml) {
    if (!ml) return;
    for (size_t i = 0; i < ml->len; i++) {
        MdLine *ln = &ml->lines[i];
        for (size_t j = 0; j < ln->n_spans; j++) free(ln->spans[j].text);
        free(ln->spans);
    }
    free(ml->lines);
    memset(ml, 0, sizeof(*ml));
}

/* ---------- Wrapping Over MdSpanVec ---------- */

typedef struct {
    size_t idx;
    size_t off;
} SvPos;

static bool sv_at_end(const MdSpanVec *sv, SvPos p) {
    return p.idx >= sv->len;
}

static bool sv_pos_eq(SvPos a, SvPos b) {
    return a.idx == b.idx && a.off == b.off;
}

static unsigned char sv_peek_byte(const MdSpanVec *sv, SvPos p) {
    if (p.idx >= sv->len) return '\0';
    return (unsigned char)sv->items[p.idx].text[p.off];
}

static SvPos sv_advance(const MdSpanVec *sv, SvPos p) {
    if (p.idx >= sv->len) return p;
    const MdRawSpan *sp = &sv->items[p.idx];
    p.off = md_utf8_next(sp->text, sp->len, p.off);
    while (p.idx < sv->len && p.off >= sv->items[p.idx].len) {
        p.idx++;
        p.off = 0;
    }
    return p;
}

static SvPos sv_skip_spaces(const MdSpanVec *sv, SvPos p) {
    while (!sv_at_end(sv, p) && sv_peek_byte(sv, p) == ' ') {
        p = sv_advance(sv, p);
    }
    return p;
}

static void sv_emit_slice(MdLine *ln, const MdSpanVec *sv, SvPos start, SvPos end) {
    for (size_t i = start.idx; i <= end.idx && i < sv->len; i++) {
        size_t s0 = (i == start.idx) ? start.off : 0;
        size_t s1 = (i == end.idx) ? end.off : sv->items[i].len;
        if (s1 > s0) {
            md_line_push_span(ln, sv->items[i].text + s0, s1 - s0, sv->items[i].st);
        }
    }
}

static void sv_find_wrap_break(const MdSpanVec *sv, SvPos pos, int avail,
                               SvPos *emit_end_out, SvPos *next_pos_out) {
    SvPos cur = pos;
    SvPos ws_pos = pos;
    bool has_ws = false;
    bool seen_non_space = false;
    bool prev_space = false;
    int cols = 0;

    while (!sv_at_end(sv, cur) && cols < avail) {
        if (sv_peek_byte(sv, cur) == ' ') {
            if (seen_non_space && !prev_space) {
                has_ws = true;
                ws_pos = cur;
            }
            prev_space = true;
        } else {
            seen_non_space = true;
            prev_space = false;
        }
        cur = sv_advance(sv, cur);
        cols++;
    }

    SvPos emit_end;
    SvPos next_pos;
    if (sv_at_end(sv, cur)) {
        emit_end = cur;
        next_pos = cur;
    } else if (sv_peek_byte(sv, cur) == ' ') {
        emit_end = (prev_space && has_ws) ? ws_pos : cur;
        next_pos = sv_skip_spaces(sv, cur);
    } else if (has_ws) {
        emit_end = ws_pos;
        next_pos = sv_skip_spaces(sv, ws_pos);
    } else {
        emit_end = cur;
        next_pos = cur;
    }

    if (sv_pos_eq(emit_end, pos) && !sv_at_end(sv, pos)) {
        emit_end = sv_advance(sv, pos);
        next_pos = emit_end;
    }
    *emit_end_out = emit_end;
    *next_pos_out = next_pos;
}

int md_prefix_cols(const MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_pfx) {
    const char *opfx = (out->len == 0) ? cfg->outer_first : cfg->outer_cont;
    return (opfx ? (int)md_utf8_cols(opfx, strlen(opfx)) : 0) +
           (inner_pfx ? md_spanvec_cols(inner_pfx) : 0);
}

void md_append_prefixes(MdLine *ln, const MdRenderCfg *cfg, bool use_outer_first,
                        const MdSpanVec *inner_pfx) {
    const char *opfx = use_outer_first ? cfg->outer_first : cfg->outer_cont;
    if (opfx && *opfx) {
        MdStyle ost = { cfg->prefix_fg, 0, false, cfg->base_bold, false, false, false };
        md_line_push_span(ln, opfx, strlen(opfx), ost);
    }
    if (inner_pfx) {
        for (size_t i = 0; i < inner_pfx->len; i++) {
            md_line_push_span(ln, inner_pfx->items[i].text, inner_pfx->items[i].len,
                              inner_pfx->items[i].st);
        }
    }
}

void md_emit_wrapped(MdLines *out, const MdRenderCfg *cfg,
                     const MdSpanVec *inner_first, const MdSpanVec *inner_cont,
                     const MdSpanVec *content, int line_bg, bool has_line_bg) {
    if (!content || content->len == 0) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, line_bg, has_line_bg);
        md_append_prefixes(ln, cfg, uof, inner_first);
        return;
    }

    SvPos pos = {0, 0};
    bool first_sub = true;
    while (!sv_at_end(content, pos)) {
        bool uof = (out->len == 0);
        const MdSpanVec *ipfx = first_sub ? inner_first : inner_cont;
        int avail = cfg->width - md_prefix_cols(out, cfg, ipfx);
        if (avail < 8) avail = 8;

        SvPos emit_end, next_pos;
        sv_find_wrap_break(content, pos, avail, &emit_end, &next_pos);

        MdLine *ln = md_lines_add(out, line_bg, has_line_bg);
        md_append_prefixes(ln, cfg, uof, ipfx);
        sv_emit_slice(ln, content, pos, emit_end);

        pos = next_pos;
        first_sub = false;
    }
}

/* ---------- Table Cell Wrapping & Emission ---------- */

void md_wrap_cell_to_lines(const MdSpanVec *sv, int col_w, MdLines *cell_lines) {
    *cell_lines = (MdLines){0};
    if (!sv || sv->len == 0) {
        md_lines_add(cell_lines, 0, false);
        return;
    }
    SvPos pos = {0, 0};
    while (!sv_at_end(sv, pos)) {
        SvPos emit_end, next_pos;
        sv_find_wrap_break(sv, pos, col_w, &emit_end, &next_pos);
        MdLine *ln = md_lines_add(cell_lines, 0, false);
        sv_emit_slice(ln, sv, pos, emit_end);
        pos = next_pos;
    }
}

void md_emit_spaces_span(MdLine *ln, int count, MdStyle st) {
    if (count <= 0) return;
    char stack_buf[64];
    char *buf = count < (int)sizeof(stack_buf) ? stack_buf : (char *)malloc((size_t)count + 1);
    if (!buf) abort();
    memset(buf, ' ', (size_t)count);
    buf[count] = '\0';
    md_line_push_span(ln, buf, (size_t)count, st);
    if (buf != stack_buf) free(buf);
}

void md_table_fit_widths(const int *nat_w, size_t n_cols, int avail, int *col_w) {
    int sep_cols = 1 + 3 * (int)(n_cols - 1);
    int total_nat = 0;
    for (size_t c = 0; c < n_cols; c++) total_nat += nat_w[c];

    if (sep_cols + total_nat <= avail) {
        for (size_t c = 0; c < n_cols; c++) col_w[c] = nat_w[c];
        return;
    }
    int budget = avail - sep_cols;
    if (budget < (int)n_cols * 3) {
        for (size_t c = 0; c < n_cols; c++) col_w[c] = 3;
        return;
    }
    int used = 0;
    for (size_t c = 0; c < n_cols; c++) {
        int w = (int)((long long)nat_w[c] * budget / (total_nat > 0 ? total_nat : 1));
        if (w < 3) w = 3;
        col_w[c] = w;
        used += w;
    }
    while (used > budget) {
        size_t best = 0;
        for (size_t c = 1; c < n_cols; c++) {
            if (col_w[c] > col_w[best]) best = c;
        }
        if (col_w[best] <= 3) break;
        col_w[best]--;
        used--;
    }
}

void md_table_emit_sep(MdLines *out, const MdRenderCfg *cfg, const int *col_w,
                       size_t n_cols, MdStyle sep_st) {
    bool uof = (out->len == 0);
    MdLine *ln = md_lines_add(out, cfg->base_bg, cfg->has_base_bg);
    md_append_prefixes(ln, cfg, uof, NULL);
    md_line_push_span(ln, " ", 1, sep_st);
    Buf hb;
    buf_init(&hb);
    for (size_t c = 0; c < n_cols; c++) {
        if (c > 0) buf_puts(&hb, "\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80");
        for (int k = 0; k < col_w[c]; k++) buf_puts(&hb, "\xe2\x94\x80");
    }
    if (hb.data && hb.len > 0) md_line_push_span(ln, hb.data, hb.len, sep_st);
    buf_free(&hb);
}

void md_table_emit_row(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *row_cells,
                       const MdColAlign *aligns, const int *col_w, size_t n_cols,
                       MdStyle sep_st, MdStyle pad_st) {
    MdLines *cell_lines = (MdLines *)calloc(n_cols, sizeof(MdLines));
    if (!cell_lines) abort();

    size_t max_h = 1;
    for (size_t c = 0; c < n_cols; c++) {
        md_wrap_cell_to_lines(&row_cells[c], col_w[c], &cell_lines[c]);
        if (cell_lines[c].len > max_h) max_h = cell_lines[c].len;
    }

    for (size_t sub = 0; sub < max_h; sub++) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, cfg->base_bg, cfg->has_base_bg);
        md_append_prefixes(ln, cfg, uof, NULL);
        md_line_push_span(ln, " ", 1, pad_st);

        for (size_t c = 0; c < n_cols; c++) {
            if (c > 0) md_line_push_span(ln, " \xe2\x94\x82 ", 5, sep_st);
            int sw = 0;
            MdLine *cln = (sub < cell_lines[c].len) ? &cell_lines[c].lines[sub] : NULL;
            if (cln) {
                for (size_t s = 0; s < cln->n_spans; s++) {
                    sw += (int)md_utf8_cols(cln->spans[s].text, cln->spans[s].len);
                }
            }
            int pad = col_w[c] > sw ? col_w[c] - sw : 0;
            MdColAlign al = (c < 32) ? aligns[c] : MD_ALIGN_LEFT;
            int lpad = (al == MD_ALIGN_RIGHT) ? pad : (al == MD_ALIGN_CENTER) ? (pad / 2) : 0;
            int rpad = pad - lpad;

            md_emit_spaces_span(ln, lpad, pad_st);
            if (cln) {
                for (size_t s = 0; s < cln->n_spans; s++) {
                    MdSpan *sp = &cln->spans[s];
                    MdStyle sst = { sp->fg, sp->bg, sp->has_bg, sp->bold, sp->italic, sp->underline, sp->strike };
                    md_line_push_span(ln, sp->text, sp->len, sst);
                }
            }
            md_emit_spaces_span(ln, rpad, pad_st);
        }
    }

    for (size_t c = 0; c < n_cols; c++) md_lines_free(&cell_lines[c]);
    free(cell_lines);
}
