#include "bs_agent.h"

/* ---------- UTF-8 & String Helpers ---------- */

size_t md_utf8_next(const char *s, size_t len, size_t i) {
    if (i >= len) return len;
    unsigned char c = (unsigned char)s[i];
    size_t a = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
    if (i + a > len) return len;
    for (size_t k = 1; k < a; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) return i + 1;
    return i + a;
}

size_t md_utf8_cols(const char *s, size_t len) {
    if (!s || len == 0) return 0;
    size_t i = 0;
    while (i < len && (unsigned char)s[i] < 0x80) i++;
    if (i == len) return len;
    size_t cols = i;
    for (; i < len; i = md_utf8_next(s, len, i)) cols++;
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

/* ---------- Styles & Span Vectors ---------- */

static bool style_eq(const MdStyle *a, const MdStyle *b) {
    return a->fg == b->fg && a->has_bg == b->has_bg && (!a->has_bg || a->bg == b->bg) &&
           a->bold == b->bold && a->italic == b->italic &&
           a->underline == b->underline && a->strike == b->strike;
}

void md_spanvec_init(MdSpanVec *sv) { *sv = (MdSpanVec){0}; }

void md_spanvec_free(MdSpanVec *sv) {
    if (!sv) return;
    for (size_t i = 0; i < sv->len; i++) free(sv->items[i].text);
    free(sv->items);
    *sv = (MdSpanVec){0};
}

void md_spanvec_push(MdSpanVec *sv, const char *s, size_t len, MdStyle st) {
    if (!sv || !s || len == 0) return;
    if (sv->len > 0 && style_eq(&sv->items[sv->len - 1].st, &st)) {
        MdRawSpan *prev = &sv->items[sv->len - 1];
        size_t need = prev->len + len + 1;
        if (need > prev->cap) {
            size_t ncap = prev->cap ? prev->cap : (prev->len + 1);
            while (ncap < need) ncap *= 2;
            char *p = (char *)realloc(prev->text, ncap);
            if (!p) abort();
            prev->text = p; prev->cap = ncap;
        }
        memcpy(prev->text + prev->len, s, len);
        prev->len += len; prev->text[prev->len] = '\0';
        return;
    }
    if (sv->len == sv->cap) {
        sv->cap = sv->cap ? sv->cap * 2 : 8;
        sv->items = (MdRawSpan *)realloc(sv->items, sv->cap * sizeof(MdRawSpan));
        if (!sv->items) abort();
    }
    size_t scap = len + 16;
    char *cp = (char *)malloc(scap); if (!cp) abort();
    memcpy(cp, s, len); cp[len] = '\0';
    sv->items[sv->len++] = (MdRawSpan){ cp, len, scap, st };
}

void md_spanvec_puts(MdSpanVec *sv, const char *s, MdStyle st) {
    if (s && *s) md_spanvec_push(sv, s, strlen(s), st);
}

int md_spanvec_cols(const MdSpanVec *sv) {
    int cols = 0;
    for (size_t i = 0; i < sv->len; i++) cols += (int)md_utf8_cols(sv->items[i].text, sv->items[i].len);
    return cols;
}

void md_line_push_span(MdLine *ln, const char *s, size_t len, MdStyle st) {
    if (!ln || !s || len == 0) return;
    if (ln->n_spans > 0) {
        MdSpan *prev = &ln->spans[ln->n_spans - 1];
        MdStyle pst = { prev->fg, prev->bg, prev->has_bg, prev->bold, prev->italic, prev->underline, prev->strike };
        if (style_eq(&pst, &st)) {
            size_t need = prev->len + len + 1;
            if (need > prev->cap) {
                size_t ncap = prev->cap ? prev->cap : (prev->len + 1);
                while (ncap < need) ncap *= 2;
                char *p = (char *)realloc(prev->text, ncap);
                if (!p) abort();
                prev->text = p; prev->cap = ncap;
            }
            memcpy(prev->text + prev->len, s, len);
            prev->len += len; prev->text[prev->len] = '\0';
            return;
        }
    }
    if (ln->n_spans == ln->cap_spans) {
        ln->cap_spans = ln->cap_spans ? ln->cap_spans * 2 : 4;
        ln->spans = (MdSpan *)realloc(ln->spans, ln->cap_spans * sizeof(MdSpan));
        if (!ln->spans) abort();
    }
    size_t scap = len + 16;
    char *cp = (char *)malloc(scap); if (!cp) abort();
    memcpy(cp, s, len); cp[len] = '\0';
    ln->spans[ln->n_spans++] = (MdSpan){
        cp, len, st.fg, st.bg, st.has_bg, st.bold, st.italic, st.underline, st.strike, scap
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

typedef struct { size_t idx, off; } SvPos;

static bool sv_at_end(const MdSpanVec *sv, SvPos p) { return p.idx >= sv->len; }
static bool sv_pos_eq(SvPos a, SvPos b) { return a.idx == b.idx && a.off == b.off; }

static unsigned char sv_peek_byte(const MdSpanVec *sv, SvPos p) {
    return (p.idx < sv->len) ? (unsigned char)sv->items[p.idx].text[p.off] : '\0';
}

static SvPos sv_advance(const MdSpanVec *sv, SvPos p) {
    if (p.idx >= sv->len) return p;
    const MdRawSpan *sp = &sv->items[p.idx];
    p.off = md_utf8_next(sp->text, sp->len, p.off);
    while (p.idx < sv->len && p.off >= sv->items[p.idx].len) { p.idx++; p.off = 0; }
    return p;
}

static SvPos sv_skip_spaces(const MdSpanVec *sv, SvPos p) {
    while (!sv_at_end(sv, p) && sv_peek_byte(sv, p) == ' ') p = sv_advance(sv, p);
    return p;
}

static void sv_emit_slice(MdLine *ln, const MdSpanVec *sv, SvPos start, SvPos end) {
    for (size_t i = start.idx; i <= end.idx && i < sv->len; i++) {
        size_t s0 = (i == start.idx) ? start.off : 0;
        size_t s1 = (i == end.idx) ? end.off : sv->items[i].len;
        if (s1 > s0) md_line_push_span(ln, sv->items[i].text + s0, s1 - s0, sv->items[i].st);
    }
}

static void sv_find_wrap_break(const MdSpanVec *sv, SvPos pos, int avail,
                               SvPos *emit_end_out, SvPos *next_pos_out) {
    SvPos cur = pos, ws_pos = pos;
    bool has_ws = false, seen_non_space = false, prev_space = false;
    int cols = 0;

    while (!sv_at_end(sv, cur) && cols < avail) {
        const MdRawSpan *sp = &sv->items[cur.idx];
        while (cur.off < sp->len && cols < avail) {
            unsigned char b = (unsigned char)sp->text[cur.off];
            if (b < 0x80) {
                if (b == ' ') {
                    if (seen_non_space && !prev_space) { has_ws = true; ws_pos = cur; }
                    prev_space = true;
                } else {
                    seen_non_space = true;
                    prev_space = false;
                }
                cur.off++;
                cols++;
            } else {
                seen_non_space = true;
                prev_space = false;
                cur.off = md_utf8_next(sp->text, sp->len, cur.off);
                cols++;
            }
        }
        while (cur.idx < sv->len && cur.off >= sv->items[cur.idx].len) { cur.idx++; cur.off = 0; }
    }

    SvPos emit_end, next_pos;
    if (sv_at_end(sv, cur)) {
        emit_end = cur; next_pos = cur;
    } else if (sv_peek_byte(sv, cur) == ' ') {
        emit_end = (prev_space && has_ws) ? ws_pos : cur;
        next_pos = sv_skip_spaces(sv, cur);
    } else if (has_ws) {
        emit_end = ws_pos;
        next_pos = sv_skip_spaces(sv, ws_pos);
    } else {
        emit_end = cur; next_pos = cur;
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

static void append_prefixes(MdLine *ln, const MdRenderCfg *cfg, bool use_outer_first,
                            const MdSpanVec *inner_pfx) {
    const char *opfx = use_outer_first ? cfg->outer_first : cfg->outer_cont;
    if (opfx && *opfx) {
        MdStyle ost = { cfg->prefix_fg, 0, false, cfg->base_bold, false, false, false };
        md_line_push_span(ln, opfx, strlen(opfx), ost);
    }
    if (inner_pfx) {
        for (size_t i = 0; i < inner_pfx->len; i++)
            md_line_push_span(ln, inner_pfx->items[i].text, inner_pfx->items[i].len, inner_pfx->items[i].st);
    }
}

void md_emit_wrapped(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_first,
                     const MdSpanVec *inner_cont, const MdSpanVec *content, int line_bg, bool has_line_bg) {
    if (!content || content->len == 0) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, line_bg, has_line_bg);
        append_prefixes(ln, cfg, uof, inner_first);
        return;
    }

    int first_avail = cfg->width - md_prefix_cols(out, cfg, inner_first);
    if (first_avail < 8) first_avail = 8;
    if (md_spanvec_cols(content) <= first_avail) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, line_bg, has_line_bg);
        append_prefixes(ln, cfg, uof, inner_first);
        for (size_t i = 0; i < content->len; i++) {
            if (content->items[i].len > 0)
                md_line_push_span(ln, content->items[i].text, content->items[i].len, content->items[i].st);
        }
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
        append_prefixes(ln, cfg, uof, ipfx);
        sv_emit_slice(ln, content, pos, emit_end);

        pos = next_pos;
        first_sub = false;
    }
}

/* ---------- Table Cell Wrapping & Emission ---------- */

void md_wrap_cell_to_lines(const MdSpanVec *sv, int col_w, MdLines *cell_lines) {
    *cell_lines = (MdLines){0};
    if (!sv || sv->len == 0) { md_lines_add(cell_lines, 0, false); return; }
    if (md_spanvec_cols(sv) <= col_w) {
        MdLine *ln = md_lines_add(cell_lines, 0, false);
        for (size_t i = 0; i < sv->len; i++) {
            if (sv->items[i].len > 0) md_line_push_span(ln, sv->items[i].text, sv->items[i].len, sv->items[i].st);
        }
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

static void emit_spaces_span(MdLine *ln, int count, MdStyle st) {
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
    int sep_cols = 1 + 3 * (int)(n_cols - 1), total_nat = 0;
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
        for (size_t c = 1; c < n_cols; c++) if (col_w[c] > col_w[best]) best = c;
        if (col_w[best] <= 3) break;
        col_w[best]--; used--;
    }
}

void md_table_emit_sep(MdLines *out, const MdRenderCfg *cfg, const int *col_w, size_t n_cols, MdStyle sep_st) {
    bool uof = (out->len == 0);
    MdLine *ln = md_lines_add(out, cfg->base_bg, cfg->has_base_bg);
    append_prefixes(ln, cfg, uof, NULL);
    md_line_push_span(ln, " ", 1, sep_st);
    size_t need = (n_cols > 0 ? (n_cols - 1) * 9 : 0);
    for (size_t c = 0; c < n_cols; c++) if (col_w[c] > 0) need += (size_t)col_w[c] * 3;
    char sbuf[512];
    char *hb = (need < sizeof(sbuf)) ? sbuf : (char *)malloc(need + 1);
    if (!hb) abort();
    size_t pos = 0;
    for (size_t c = 0; c < n_cols; c++) {
        if (c > 0) { memcpy(hb + pos, "\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80", 9); pos += 9; }
        for (int k = 0; k < col_w[c]; k++) { memcpy(hb + pos, "\xe2\x94\x80", 3); pos += 3; }
    }
    hb[pos] = '\0';
    if (pos > 0) md_line_push_span(ln, hb, pos, sep_st);
    if (hb != sbuf) free(hb);
}

void md_table_emit_row(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *row_cells,
                       const MdColAlign *aligns, const int *col_w, size_t n_cols, MdStyle sep_st, MdStyle pad_st) {
    bool single_line = true;
    int cell_w_arr[32];
    int *cw = (n_cols <= 32) ? cell_w_arr : (int *)malloc(n_cols * sizeof(int));
    if (!cw) abort();
    for (size_t c = 0; c < n_cols; c++) {
        cw[c] = md_spanvec_cols(&row_cells[c]);
        if (cw[c] > col_w[c]) { single_line = false; }
    }
    if (single_line) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, cfg->base_bg, cfg->has_base_bg);
        append_prefixes(ln, cfg, uof, NULL);
        md_line_push_span(ln, " ", 1, pad_st);
        for (size_t c = 0; c < n_cols; c++) {
            if (c > 0) md_line_push_span(ln, " \xe2\x94\x82 ", 5, sep_st);
            int pad = col_w[c] > cw[c] ? col_w[c] - cw[c] : 0;
            MdColAlign al = (c < 32) ? aligns[c] : MD_ALIGN_LEFT;
            int lpad = (al == MD_ALIGN_RIGHT) ? pad : (al == MD_ALIGN_CENTER) ? (pad / 2) : 0;
            int rpad = pad - lpad;
            emit_spaces_span(ln, lpad, pad_st);
            for (size_t s = 0; s < row_cells[c].len; s++) {
                const MdRawSpan *sp = &row_cells[c].items[s];
                if (sp->len > 0) md_line_push_span(ln, sp->text, sp->len, sp->st);
            }
            emit_spaces_span(ln, rpad, pad_st);
        }
        if (cw != cell_w_arr) free(cw);
        return;
    }
    if (cw != cell_w_arr) free(cw);

    MdLines stack_cells[16];
    MdLines *cell_lines = (n_cols <= 16) ? stack_cells : (MdLines *)calloc(n_cols, sizeof(MdLines));
    if (!cell_lines) abort();
    if (n_cols <= 16) memset(cell_lines, 0, n_cols * sizeof(MdLines));

    size_t max_h = 1;
    for (size_t c = 0; c < n_cols; c++) {
        md_wrap_cell_to_lines(&row_cells[c], col_w[c], &cell_lines[c]);
        if (cell_lines[c].len > max_h) max_h = cell_lines[c].len;
    }

    for (size_t sub = 0; sub < max_h; sub++) {
        bool uof = (out->len == 0);
        MdLine *ln = md_lines_add(out, cfg->base_bg, cfg->has_base_bg);
        append_prefixes(ln, cfg, uof, NULL);
        md_line_push_span(ln, " ", 1, pad_st);

        for (size_t c = 0; c < n_cols; c++) {
            if (c > 0) md_line_push_span(ln, " \xe2\x94\x82 ", 5, sep_st);
            int sw = 0;
            MdLine *cln = (sub < cell_lines[c].len) ? &cell_lines[c].lines[sub] : NULL;
            if (cln) {
                for (size_t s = 0; s < cln->n_spans; s++)
                    sw += (int)md_utf8_cols(cln->spans[s].text, cln->spans[s].len);
            }
            int pad = col_w[c] > sw ? col_w[c] - sw : 0;
            MdColAlign al = (c < 32) ? aligns[c] : MD_ALIGN_LEFT;
            int lpad = (al == MD_ALIGN_RIGHT) ? pad : (al == MD_ALIGN_CENTER) ? (pad / 2) : 0;
            int rpad = pad - lpad;

            emit_spaces_span(ln, lpad, pad_st);
            if (cln) {
                for (size_t s = 0; s < cln->n_spans; s++) {
                    MdSpan *sp = &cln->spans[s];
                    MdStyle sst = { sp->fg, sp->bg, sp->has_bg, sp->bold, sp->italic, sp->underline, sp->strike };
                    md_line_push_span(ln, sp->text, sp->len, sst);
                }
            }
            emit_spaces_span(ln, rpad, pad_st);
        }
    }

    for (size_t c = 0; c < n_cols; c++) md_lines_free(&cell_lines[c]);
    if (cell_lines != stack_cells) free(cell_lines);
}

void md_extract_lines_sel(const MdLines *ml, int l0, int c0, int l1, int c1, Buf *out) {
    if (!ml || !out || ml->len == 0) return;
    if (l0 > l1 || (l0 == l1 && c0 > c1)) { int tl = l0, tc = c0; l0 = l1; c0 = c1; l1 = tl; c1 = tc; }
    if (l0 < 0) { l0 = 0; c0 = 0; }
    if (l1 >= (int)ml->len) { l1 = (int)ml->len - 1; c1 = INT_MAX; }
    for (int li = l0; li <= l1; li++) {
        if (li > l0) buf_push_c(out, '\n');
        int sc = (li == l0) ? c0 : 0, ec = (li == l1) ? c1 : INT_MAX, col = 0;
        size_t line_start = out->len;
        const MdLine *ln = &ml->lines[li];
        for (size_t si = 0; si < ln->n_spans; si++) {
            const MdSpan *sp = &ln->spans[si];
            for (size_t i = 0; i < sp->len; ) {
                size_t nx = md_utf8_next(sp->text, sp->len, i);
                if (col >= sc && col <= ec) buf_push(out, sp->text + i, nx - i);
                col++; i = nx;
            }
        }
        while (out->len > line_start && out->data[out->len - 1] == ' ') out->len--;
        if (out->data) out->data[out->len] = '\0';
    }
}
