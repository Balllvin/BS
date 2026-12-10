#include "bs.h"
#include "../src/tui/markdown.h"

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_STR(a, b) do { \
    const char *_sa = (a), *_sb = (b); \
    if (_sa && _sb && strcmp(_sa, _sb) == 0) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s (got '%s', expected '%s')\n", \
        __FILE__, __LINE__, #a " == " #b, _sa ? _sa : "(null)", _sb ? _sb : "(null)"); } \
} while (0)

static size_t test_utf8_cols(const char *s) {
    if (!s) return 0;
    size_t len = strlen(s), cols = 0;
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        size_t a = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
        if (i + a > len) a = len - i;
        i += a;
        cols++;
    }
    return cols;
}

static char *join_line_text(const MdLine *ln) {
    Buf b; buf_init(&b);
    for (size_t i = 0; i < ln->n_spans; i++) {
        buf_push(&b, ln->spans[i].text, ln->spans[i].len);
    }
    return buf_take(&b, NULL);
}

static int line_cols(const MdLine *ln) {
    int c = 0;
    for (size_t i = 0; i < ln->n_spans; i++) c += (int)test_utf8_cols(ln->spans[i].text);
    return c;
}

static const MdSpan *find_span_text(const MdLine *ln, const char *sub) {
    for (size_t i = 0; i < ln->n_spans; i++) {
        if (strstr(ln->spans[i].text, sub) != NULL) return &ln->spans[i];
    }
    return NULL;
}

static void test_inline_emphasis_and_snake_case(void) {
    MdLines ml = {0};

    /* **hello** -> single span "hello" with bold=true and zero '*' */
    md_render("**hello**", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    CHECK(ml.lines[0].n_spans == 1);
    CHECK_STR(ml.lines[0].spans[0].text, "hello");
    CHECK(ml.lines[0].spans[0].bold == true);
    CHECK(ml.lines[0].spans[0].italic == false);
    md_lines_free(&ml);

    /* ***both*** and __bb__ and _it_ and ~~del~~ */
    md_render("***both*** __bb__ _it_ ~~del~~", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    const MdSpan *s_both = find_span_text(&ml.lines[0], "both");
    const MdSpan *s_b = find_span_text(&ml.lines[0], "bb");
    const MdSpan *s_it = find_span_text(&ml.lines[0], "it");
    const MdSpan *s_del = find_span_text(&ml.lines[0], "del");
    CHECK(s_both && s_both->bold && s_both->italic);
    CHECK(s_b && s_b->bold && !s_b->italic);
    CHECK(s_it && s_it->italic && !s_it->bold);
    CHECK(s_del && s_del->strike);
    char *joined = join_line_text(&ml.lines[0]);
    CHECK_STR(joined, "both bb it del");
    free(joined);
    md_lines_free(&ml);

    /* snake_case identifiers stay unitalicized */
    md_render("foo_bar_baz and my_var_2", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    CHECK(ml.lines[0].n_spans == 1);
    CHECK_STR(ml.lines[0].spans[0].text, "foo_bar_baz and my_var_2");
    CHECK(ml.lines[0].spans[0].italic == false);
    CHECK(ml.lines[0].spans[0].bold == false);
    md_lines_free(&ml);

    /* Math multiplication spaces do not trigger italics */
    md_render("2 * 3 * 4", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    CHECK(ml.lines[0].n_spans == 1);
    CHECK_STR(ml.lines[0].spans[0].text, "2 * 3 * 4");
    CHECK(ml.lines[0].spans[0].italic == false);
    md_lines_free(&ml);
}

static void test_inline_code_and_links(void) {
    MdLines ml = {0};

    /* `a*b` keeps * literal, cyan on BG_HL, backticks stripped */
    md_render("run `a*b_c` now", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    const MdSpan *sc = find_span_text(&ml.lines[0], "a*b_c");
    CHECK(sc != NULL);
    if (sc) {
        CHECK_STR(sc->text, "a*b_c");
        CHECK(sc->fg == MD_C_CYAN);
        CHECK(sc->has_bg == true);
        CHECK(sc->bg == MD_C_BG_HL);
        CHECK(sc->italic == false);
    }
    char *joined = join_line_text(&ml.lines[0]);
    CHECK_STR(joined, "run a*b_c now");
    free(joined);
    md_lines_free(&ml);

    /* Multi-backtick inline code */
    md_render("``a`b``", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    CHECK(ml.lines[0].n_spans == 1);
    CHECK_STR(ml.lines[0].spans[0].text, "a`b");
    CHECK(ml.lines[0].spans[0].fg == MD_C_CYAN);
    md_lines_free(&ml);

    /* [label](url) */
    md_render("See [docs](https://en.wikipedia.org/wiki/Foo_(bar))!", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    const MdSpan *sl = find_span_text(&ml.lines[0], "docs");
    const MdSpan *su = find_span_text(&ml.lines[0], "https://en.wikipedia.org/wiki/Foo_(bar)");
    CHECK(sl && sl->fg == MD_C_TEAL && sl->underline == true);
    CHECK(su && su->fg == MD_C_COMMENT && su->underline == false);
    joined = join_line_text(&ml.lines[0]);
    CHECK(strchr(joined, '[') == NULL && strchr(joined, ']') == NULL);
    CHECK_STR(joined, "See docs (https://en.wikipedia.org/wiki/Foo_(bar))!");
    free(joined);
    md_lines_free(&ml);
}

static void test_headings_hr_and_blockquotes(void) {
    MdLines ml = {0};

    md_render("# Top\n### Sub\n---\n> quoted *text*", 40, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 4);

    CHECK_STR(ml.lines[0].spans[0].text, "Top");
    CHECK(ml.lines[0].spans[0].bold == true);
    CHECK(ml.lines[0].spans[0].fg == MD_C_TEAL);

    CHECK_STR(ml.lines[1].spans[0].text, "Sub");
    CHECK(ml.lines[1].spans[0].bold == true);
    CHECK(ml.lines[1].spans[0].fg == MD_C_BLUE1);

    CHECK(ml.lines[2].spans[0].fg == MD_C_GUTTER);
    CHECK(strstr(ml.lines[2].spans[0].text, "\xe2\x94\x80") != NULL);

    CHECK(ml.lines[3].spans[0].fg == MD_C_TEAL);
    CHECK_STR(ml.lines[3].spans[0].text, "\xe2\x94\x82 ");
    const MdSpan *sq = find_span_text(&ml.lines[3], "quoted");
    CHECK(sq && sq->italic == true && sq->fg == MD_C_FG_DARK);
    md_lines_free(&ml);

    /* #define should NOT become heading */
    md_render("#define X 1", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    CHECK_STR(ml.lines[0].spans[0].text, "#define X 1");
    CHECK(ml.lines[0].spans[0].bold == false);
    md_lines_free(&ml);
}

static void test_lists_and_hanging_indent(void) {
    MdLines ml = {0};

    md_render("- alpha beta gamma delta\n  * nested item\n1. first second third", 20,
              "\xe2\x97\x8f ", "  ", MD_C_TEAL, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len >= 4);

    char *l0 = join_line_text(&ml.lines[0]);
    char *l1 = join_line_text(&ml.lines[1]);
    CHECK(strncmp(l0, "\xe2\x97\x8f \xe2\x80\xa2 alpha", strlen("\xe2\x97\x8f \xe2\x80\xa2 alpha")) == 0);
    /* Wrapped continuation of "- " has 2 spaces outer cont_prefix + 2 spaces hanging indent = 4 spaces */
    CHECK(strncmp(l1, "    ", 4) == 0);
    free(l0);
    free(l1);

    bool found_nested = false, found_ord = false;
    for (size_t i = 0; i < ml.len; i++) {
        char *s = join_line_text(&ml.lines[i]);
        if (strstr(s, "    \xe2\x80\xa2 nested")) found_nested = true;
        if (strstr(s, "  1. first")) found_ord = true;
        CHECK(line_cols(&ml.lines[i]) <= 20);
        free(s);
    }
    CHECK(found_nested);
    CHECK(found_ord);
    md_lines_free(&ml);
}

static void test_fenced_code_blocks_and_unclosed_stream(void) {
    MdLines ml = {0};

    const char *src = "```c\nint *p = a_b_c;\n# not heading\n```";
    md_render(src, 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 4);

    char *hdr = join_line_text(&ml.lines[0]);
    CHECK(strstr(hdr, "\xe2\x95\xad\xe2\x94\x80 c") != NULL);
    CHECK(ml.lines[0].spans[0].fg == MD_C_COMMENT);
    free(hdr);

    char *c1 = join_line_text(&ml.lines[1]);
    char *c2 = join_line_text(&ml.lines[2]);
    CHECK(strstr(c1, "int *p = a_b_c;") != NULL);
    CHECK(strstr(c2, "# not heading") != NULL);
    CHECK(ml.lines[1].has_line_bg == true && ml.lines[1].line_bg == MD_C_BG_HL);
    CHECK(ml.lines[2].has_line_bg == true && ml.lines[2].line_bg == MD_C_BG_HL);
    free(c1);
    free(c2);

    char *ftr = join_line_text(&ml.lines[3]);
    CHECK(strstr(ftr, "\xe2\x95\xb0\xe2\x94\x80") != NULL);
    free(ftr);
    md_lines_free(&ml);

    /* Unclosed fence mid-stream */
    md_render("```py\nx = *y*\n", 80, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 2);
    char *py = join_line_text(&ml.lines[1]);
    CHECK(strstr(py, "x = *y*") != NULL);
    CHECK(ml.lines[1].has_line_bg == true && ml.lines[1].line_bg == MD_C_BG_HL);
    free(py);
    md_lines_free(&ml);
}

static void test_tables(void) {
    MdLines ml = {0};
    const char *tbl =
        "| Name | Count |\n"
        "| :--- | ---: |\n"
        "| **Alice** | `42` |\n"
        "| Bob | 7 |\n";
    md_render(tbl, 60, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len == 4);

    const MdSpan *hd = find_span_text(&ml.lines[0], "Name");
    CHECK(hd && hd->bold == true && hd->fg == MD_C_TEAL);
    CHECK(find_span_text(&ml.lines[1], "\xe2\x94\x80\xe2\x94\xbc\xe2\x94\x80") != NULL);

    char *r2 = join_line_text(&ml.lines[2]);
    char *r3 = join_line_text(&ml.lines[3]);
    CHECK(strstr(r2, "Alice") != NULL && strstr(r2, "42") != NULL);
    CHECK(strstr(r2, "**") == NULL && strstr(r2, "`") == NULL);
    CHECK(strstr(r3, "Bob") != NULL && strstr(r3, "   7") != NULL); /* right aligned */
    free(r2);
    free(r3);
    md_lines_free(&ml);

    /* Narrow table respects width without dropping text */
    md_render("| ColumnOne | ColumnTwo |\n|---|---|\n| longvalueone | longvaluetwo |",
              24, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len >= 3);
    for (size_t i = 0; i < ml.len; i++) {
        CHECK(line_cols(&ml.lines[i]) <= 24);
    }
    md_lines_free(&ml);
}

static void test_wrapping_utf8_and_streaming_safety(void) {
    MdLines ml = {0};

    /* Wrapping respects width with UTF-8 */
    md_render("caf\xc3\xa9 r\xc3\xa9sum\xc3\xa9 na\xc3\xafve fianc\xc3\xa9", 14,
              "\xe2\x97\x8f ", "  ", MD_C_TEAL, MD_C_FG, MD_C_BG, false, false, &ml);
    CHECK(ml.len >= 2);
    for (size_t i = 0; i < ml.len; i++) {
        CHECK(line_cols(&ml.lines[i]) <= 14);
    }
    md_lines_free(&ml);

    /* Streaming unclosed delimiters do not drop text or hang */
    const char *streams[] = {
        "**unclosed bold",
        "`unclosed code",
        "[unclosed](http://example",
        "~~unclosed strike",
        "***triple unclosed",
        "__",
        "",
        "   \t  \r\n"
    };
    for (size_t i = 0; i < sizeof(streams) / sizeof(streams[0]); i++) {
        md_render(streams[i], 30, "\xe2\x97\x8f ", "  ", MD_C_TEAL, MD_C_FG, MD_C_BG, false, false, &ml);
        CHECK(ml.len >= 1);
        md_lines_free(&ml);
    }

    md_render("**hello", 40, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    char *s0 = join_line_text(&ml.lines[0]);
    CHECK(strstr(s0, "hello") != NULL);
    free(s0);
    md_lines_free(&ml);

    md_render("[foo](", 40, "", "", MD_C_FG, MD_C_FG, MD_C_BG, false, false, &ml);
    char *s1 = join_line_text(&ml.lines[0]);
    CHECK_STR(s1, "[foo](");
    free(s1);
    md_lines_free(&ml);
}

int main(void) {
    test_inline_emphasis_and_snake_case();
    test_inline_code_and_links();
    test_headings_hr_and_blockquotes();
    test_lists_and_hanging_indent();
    test_fenced_code_blocks_and_unclosed_stream();
    test_tables();
    test_wrapping_utf8_and_streaming_safety();

    printf("test_markdown: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
