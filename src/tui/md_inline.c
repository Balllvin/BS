#include "md_int.h"

/* ---------- Inline Markdown Parser ---------- */

static bool is_md_punct(char c) {
    return strchr("!\"#$%&'()*+,-./:;<=>?@[\\]^_`{|}~", c) != NULL;
}

static bool is_ascii_word(unsigned char c) {
    return c < 0x80 && (isalnum(c) || c == '_');
}

/* Skip inline code span starting at backtick run of length n. Returns index after closing ticks, or pos + n if unclosed. */
size_t md_find_code_span_end(const char *s, size_t len, size_t pos, size_t n,
                              size_t *inner_end_out) {
    size_t j = pos + n;
    while (j < len) {
        if (s[j] == '`') {
            size_t m = md_count_char_run(s, len, j, '`');
            if (m == n) {
                if (inner_end_out) *inner_end_out = j;
                return j + m;
            }
            j += m;
        } else {
            j++;
        }
    }
    return pos + n;
}

static bool can_open_delim(const char *s, size_t len, size_t i, char ch, size_t dlen) {
    if (i + dlen >= len) return false;
    if (isspace((unsigned char)s[i + dlen])) return false;
    if (ch == '_' && i > 0 && is_ascii_word((unsigned char)s[i - 1])) return false;
    return true;
}

static bool can_close_delim(const char *s, size_t len, size_t start, size_t j, char ch, size_t dlen) {
    if (j <= start) return false;
    if (isspace((unsigned char)s[j - 1])) return false;
    if (ch == '_' && j + dlen < len && is_ascii_word((unsigned char)s[j + dlen])) return false;
    return true;
}

static bool find_closing_delim(const char *s, size_t len, size_t start, char ch, size_t dlen,
                               size_t *close_pos_out) {
    size_t j = start;
    size_t fallback = 0;
    bool has_fallback = false;
    while (j < len) {
        if (s[j] == '\\' && j + 1 < len && is_md_punct(s[j + 1])) {
            j += 2;
            continue;
        }
        if (s[j] == '`') {
            size_t tn = md_count_char_run(s, len, j, '`');
            j = md_find_code_span_end(s, len, j, tn, NULL);
            continue;
        }
        if (s[j] == ch) {
            size_t run = md_count_char_run(s, len, j, ch);
            if (run == dlen && can_close_delim(s, len, start, j, ch, dlen)) {
                *close_pos_out = j;
                return true;
            }
            if (!has_fallback && run > dlen && (ch == '*' || ch == '_') &&
                can_close_delim(s, len, start, j + (run - dlen), ch, dlen)) {
                has_fallback = true;
                fallback = j + (run - dlen);
            }
            j += run;
            continue;
        }
        j++;
    }
    if (has_fallback) {
        *close_pos_out = fallback;
        return true;
    }
    return false;
}

static bool find_link_end(const char *s, size_t len, size_t i,
                          size_t *lbl_end_out, size_t *url_end_out) {
    size_t j = i + 1;
    int bdepth = 1;
    while (j < len && bdepth > 0) {
        if (s[j] == '\\' && j + 1 < len && is_md_punct(s[j + 1])) { j += 2; continue; }
        if (s[j] == '`') {
            size_t tn = md_count_char_run(s, len, j, '`');
            j = md_find_code_span_end(s, len, j, tn, NULL);
            continue;
        }
        if (s[j] == '[') bdepth++;
        else if (s[j] == ']') {
            bdepth--;
            if (bdepth == 0) break;
        }
        j++;
    }
    if (bdepth != 0 || j + 1 >= len || s[j + 1] != '(') return false;

    size_t k = j + 2;
    int pdepth = 1;
    while (k < len && pdepth > 0) {
        if (s[k] == '\\' && k + 1 < len && is_md_punct(s[k + 1])) { k += 2; continue; }
        if (s[k] == '(') pdepth++;
        else if (s[k] == ')') {
            pdepth--;
            if (pdepth == 0) break;
        }
        k++;
    }
    if (pdepth != 0) return false;
    *lbl_end_out = j;
    *url_end_out = k;
    return true;
}

void md_parse_inline(const char *s, size_t len, MdStyle st, MdSpanVec *out) {
    size_t i = 0;
    size_t lit_start = 0;

    while (i < len) {
        char c = s[i];

        if (c == '\\' && i + 1 < len && is_md_punct(s[i + 1])) {
            md_spanvec_push(out, s + lit_start, i - lit_start, st);
            md_spanvec_push(out, s + i + 1, 1, st);
            i += 2;
            lit_start = i;
            continue;
        }

        if (c == '`') {
            size_t tn = md_count_char_run(s, len, i, '`');
            size_t cend = 0;
            size_t after = md_find_code_span_end(s, len, i, tn, &cend);
            if (cend > 0) {
                md_spanvec_push(out, s + lit_start, i - lit_start, st);
                const char *code = s + i + tn;
                size_t clen = cend - (i + tn);
                if (clen >= 2 && code[0] == ' ' && code[clen - 1] == ' ') {
                    bool all_sp = true;
                    for (size_t k = 0; k < clen; k++) {
                        if (code[k] != ' ') { all_sp = false; break; }
                    }
                    if (!all_sp) { code++; clen--; if (clen > 0) clen--; }
                }
                MdStyle cst = st;
                cst.fg = C_CYAN;
                cst.bg = C_BG_HL;
                cst.has_bg = true;
                cst.italic = false;
                if (clen > 0) md_spanvec_push(out, code, clen, cst);
                i = after;
                lit_start = i;
                continue;
            }
            i += tn;
            continue;
        }

        if (c == '*' || c == '_') {
            size_t run = md_count_char_run(s, len, i, c);
            size_t try_lens[3] = {0, 0, 0};
            size_t n_try = 0;
            if (run >= 3) { try_lens[0] = 3; try_lens[1] = 1; try_lens[2] = 2; n_try = 3; }
            else if (run == 2) { try_lens[0] = 2; try_lens[1] = 1; n_try = 2; }
            else { try_lens[0] = 1; n_try = 1; }

            bool matched = false;
            for (size_t t = 0; t < n_try; t++) {
                size_t dl = try_lens[t];
                if (!can_open_delim(s, len, i, c, dl)) continue;
                size_t close_pos = 0;
                if (find_closing_delim(s, len, i + dl, c, dl, &close_pos)) {
                    md_spanvec_push(out, s + lit_start, i - lit_start, st);
                    MdStyle nst = st;
                    if (dl == 3) { nst.bold = true; nst.italic = true; }
                    else if (dl == 2) { nst.bold = true; }
                    else { nst.italic = true; }
                    md_parse_inline(s + i + dl, close_pos - (i + dl), nst, out);
                    i = close_pos + dl;
                    lit_start = i;
                    matched = true;
                    break;
                }
            }
            if (!matched) i += run;
            continue;
        }

        if (c == '~') {
            size_t run = md_count_char_run(s, len, i, '~');
            if (run == 2 && can_open_delim(s, len, i, '~', 2)) {
                size_t close_pos = 0;
                if (find_closing_delim(s, len, i + 2, '~', 2, &close_pos)) {
                    md_spanvec_push(out, s + lit_start, i - lit_start, st);
                    MdStyle nst = st;
                    nst.strike = true;
                    md_parse_inline(s + i + 2, close_pos - (i + 2), nst, out);
                    i = close_pos + 2;
                    lit_start = i;
                    continue;
                }
            }
            i += run;
            continue;
        }

        if (c == '[') {
            size_t lbl_end = 0, url_end = 0;
            if (find_link_end(s, len, i, &lbl_end, &url_end)) {
                md_spanvec_push(out, s + lit_start, i - lit_start, st);
                const char *lbl = s + i + 1;
                size_t lbl_len = lbl_end - (i + 1);
                const char *url = s + lbl_end + 2;
                size_t url_len = url_end - (lbl_end + 2);

                MdStyle lst = st;
                lst.fg = C_TEAL;
                lst.underline = true;
                md_parse_inline(lbl, lbl_len, lst, out);

                bool same_text = (url_len == lbl_len && memcmp(lbl, url, lbl_len) == 0);
                if (url_len > 0 && !same_text) {
                    MdStyle ust = st;
                    ust.fg = C_COMMENT;
                    ust.underline = false;
                    md_spanvec_puts(out, " (", ust);
                    md_spanvec_push(out, url, url_len, ust);
                    md_spanvec_puts(out, ")", ust);
                }
                i = url_end + 1;
                lit_start = i;
                continue;
            }
        }

        i++;
    }

    md_spanvec_push(out, s + lit_start, len - lit_start, st);
}
