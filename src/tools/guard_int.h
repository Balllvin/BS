#ifndef BS_TOOLS_GUARD_INT_H
#define BS_TOOLS_GUARD_INT_H

#include "bs.h"

#define GUARD_MAX_DEPTH 12
#define GUARD_DYN_MARK "\x01dyn\x01"

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} StrVec;

typedef struct {
    StrVec words;
    StrVec redirects;
    StrVec heredocs;
    StrVec herestrings;
    bool piped_into;
} LexCmd;

typedef struct {
    LexCmd *cmds;
    size_t n_cmds;
    size_t cap_cmds;
    StrVec inner;
    StrVec unknowns;
} LexResult;

typedef struct {
    ShellAnalysis *out;
    int reason_prio;
} AnalysisState;

void *guard_vec_grow(void *p, size_t *cap, size_t elem_sz, size_t init_cap);
void guard_sv_push_n(StrVec *v, const char *s, size_t len);
void guard_sv_push(StrVec *v, const char *s);
void guard_sv_free(StrVec *v);
void guard_lex_script(const char *src, LexResult *out);
void guard_lex_result_free(LexResult *r);
char *guard_join_words_replace_dyn(char *const *words, size_t n, const char *dyn_repl);

const char *guard_path_base(const char *w);
bool guard_has_dyn(const char *s);
bool guard_is_ident_start(char c);
bool guard_is_word_ch(char c);
bool guard_in_strv(const char *s, const char *const *v);
bool guard_in_words(const char *s, const char *words);
const char *guard_first_arg_words(char *const *args, size_t n, const char *words);
bool guard_any_arg_prefix(char *const *args, size_t n, const char *pfx);
bool guard_has_short_flag(char *const *args, size_t n, char ch);
bool guard_is_assign(const char *s, bool shell_ok);
bool guard_is_valued_eq_opt(const char *s);
bool guard_is_alpha_c_opt(const char *s, bool last_only);
bool guard_is_mkfs_cmd(const char *s);
bool guard_is_rsync_remote(const char *s);

bool guard_code_has_delete(const char *s);
bool guard_code_has_spawn(const char *s);
bool guard_code_has_net(const char *s);
bool guard_has_fork_bomb(const char *src);

#endif
