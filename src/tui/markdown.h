#ifndef BS_MARKDOWN_H
#define BS_MARKDOWN_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    MD_C_BG = 0,
    MD_C_BG_MAIN,
    MD_C_BG_HL,
    MD_C_FG,
    MD_C_FG_DARK,
    MD_C_GUTTER,
    MD_C_COMMENT,
    MD_C_DARK3,
    MD_C_DARK5,
    MD_C_BLUE,
    MD_C_BLUE1,
    MD_C_CYAN,
    MD_C_GREEN,
    MD_C_MAGENTA,
    MD_C_ORANGE,
    MD_C_RED,
    MD_C_TEAL,
    MD_C_YELLOW,
    MD_C_PLAN,
    MD_C_PBORDER,
    MD_C_PB_ACT,
    MD_C_DEL_BG,
    MD_C_INS_BG
} MdColor;

typedef struct {
    char *text;
    size_t len;
    int fg;
    int bg;
    bool has_bg;
    bool bold;
    bool italic;
    bool underline;
    bool strike;
} MdSpan;

typedef struct {
    MdSpan *spans;
    size_t n_spans;
    size_t cap_spans;
    int line_bg;
    bool has_line_bg;
} MdLine;

typedef struct {
    MdLine *lines;
    size_t len;
    size_t cap;
} MdLines;

void md_lines_free(MdLines *ml);
void md_render(const char *text, int width,
               const char *first_prefix, const char *cont_prefix,
               int prefix_fg, int base_fg, int base_bg,
               bool has_base_bg, bool base_bold, MdLines *out);

#endif
