#ifndef BS_MD_INT_H
#define BS_MD_INT_H

#include "bs.h"
#include "markdown.h"

/* Local aliases matching tui.c palette indices (0..22) without polluting markdown.h. */
enum {
    C_BG = MD_C_BG,
    C_BG_MAIN = MD_C_BG_MAIN,
    C_BG_HL = MD_C_BG_HL,
    C_FG = MD_C_FG,
    C_FG_DARK = MD_C_FG_DARK,
    C_GUTTER = MD_C_GUTTER,
    C_COMMENT = MD_C_COMMENT,
    C_DARK3 = MD_C_DARK3,
    C_DARK5 = MD_C_DARK5,
    C_BLUE = MD_C_BLUE,
    C_BLUE1 = MD_C_BLUE1,
    C_CYAN = MD_C_CYAN,
    C_GREEN = MD_C_GREEN,
    C_MAGENTA = MD_C_MAGENTA,
    C_ORANGE = MD_C_ORANGE,
    C_RED = MD_C_RED,
    C_TEAL = MD_C_TEAL,
    C_YELLOW = MD_C_YELLOW,
    C_PLAN = MD_C_PLAN,
    C_PBORDER = MD_C_PBORDER,
    C_PB_ACT = MD_C_PB_ACT,
    C_DEL_BG = MD_C_DEL_BG,
    C_INS_BG = MD_C_INS_BG
};

typedef struct {
    int fg;
    int bg;
    bool has_bg;
    bool bold;
    bool italic;
    bool underline;
    bool strike;
} MdStyle;

typedef struct {
    char *text;
    size_t len;
    MdStyle st;
} MdRawSpan;

typedef struct {
    MdRawSpan *items;
    size_t len;
    size_t cap;
} MdSpanVec;

typedef struct {
    const char *outer_first;
    const char *outer_cont;
    int prefix_fg;
    int base_fg;
    int base_bg;
    bool has_base_bg;
    bool base_bold;
    int width;
} MdRenderCfg;

typedef enum {
    MD_ALIGN_LEFT = 0,
    MD_ALIGN_CENTER,
    MD_ALIGN_RIGHT
} MdColAlign;

/* md_wrap.c */
size_t md_utf8_next(const char *s, size_t len, size_t i);
size_t md_utf8_cols(const char *s, size_t len);
char *md_xstrndup(const char *s, size_t len);
size_t md_skip_spaces(const char *s, size_t len, size_t pos);
size_t md_count_char_run(const char *s, size_t len, size_t pos, char ch);
void md_sanitize_line(const char *s, size_t len, Buf *out);
char **md_split_sanitized_lines(const char *src, size_t *n_lines_out);

bool md_style_eq(const MdStyle *a, const MdStyle *b);
void md_spanvec_init(MdSpanVec *sv);
void md_spanvec_free(MdSpanVec *sv);
void md_spanvec_push(MdSpanVec *sv, const char *s, size_t len, MdStyle st);
void md_spanvec_puts(MdSpanVec *sv, const char *s, MdStyle st);
int md_spanvec_cols(const MdSpanVec *sv);

void md_line_push_span(MdLine *ln, const char *s, size_t len, MdStyle st);
MdLine *md_lines_add(MdLines *ml, int line_bg, bool has_line_bg);

int md_prefix_cols(const MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_pfx);
void md_append_prefixes(MdLine *ln, const MdRenderCfg *cfg, bool use_outer_first,
                        const MdSpanVec *inner_pfx);
void md_emit_wrapped(MdLines *out, const MdRenderCfg *cfg,
                     const MdSpanVec *inner_first, const MdSpanVec *inner_cont,
                     const MdSpanVec *content, int line_bg, bool has_line_bg);
void md_wrap_cell_to_lines(const MdSpanVec *sv, int col_w, MdLines *cell_lines);
void md_emit_spaces_span(MdLine *ln, int count, MdStyle st);
void md_table_fit_widths(const int *nat_w, size_t n_cols, int avail, int *col_w);
void md_table_emit_sep(MdLines *out, const MdRenderCfg *cfg, const int *col_w,
                       size_t n_cols, MdStyle sep_st);
void md_table_emit_row(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *row_cells,
                       const MdColAlign *aligns, const int *col_w, size_t n_cols,
                       MdStyle sep_st, MdStyle pad_st);

/* md_inline.c */
size_t md_find_code_span_end(const char *s, size_t len, size_t pos, size_t n,
                              size_t *inner_end_out);
void md_parse_inline(const char *s, size_t len, MdStyle st, MdSpanVec *out);

#endif
