#ifndef BS_SESSIONS_INT_H
#define BS_SESSIONS_INT_H

#include "bs.h"

#define MAX_PROJ_BODY 251
#define TRACE_IDX_BYTES 16

typedef bool (*bs_sess_proj_dir_cb)(const char *proj_dir, void *ctx);

void bs_sess_norm_path(const char *in, char *out, size_t cap);
bool bs_sess_valid_id(const char *id);
uint64_t bs_sess_stat_mtime_ms(const struct stat *st);
void bs_sess_utf8_copy_trunc(char *dst, size_t cap, const char *src, size_t max_chars);
bool bs_sess_ascii_strstr_ci(const char *hay, const char *needle);
void bs_sess_resolve_harness_dir(const BsPaths *p, bool allow_env, char *out, size_t cap);
void bs_sess_each_project_dir(const char *root, const char *cwd, bs_sess_proj_dir_cb cb, void *ctx);
bool bs_sess_find_best_log(const char *dir, Buf *out_path, char *out_name, size_t name_cap);
void bs_sess_json_str_kv(Buf *b, const char *k, const char *v, bool comma);
void bs_sess_text_of_json(const Json *c, Buf *out);
Json *bs_sess_load_titles_obj(Arena *a);
bool bs_sess_build_meta_from_cand(const char *file_path, const char *file_name,
                                  uint64_t mtime_ms, uint64_t size,
                                  const Json *titles_obj, SessionMeta *out);
bool bs_sess_find_dir_by_id(const char *id, const char *cwd, char *out_dir, size_t cap);

#endif
