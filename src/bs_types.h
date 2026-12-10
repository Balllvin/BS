#ifndef BS_TYPES_H
#define BS_TYPES_H

#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
#define _DARWIN_C_SOURCE
#endif

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define BS_NAME "BS"
#define BS_COMMAND "bscode"
#define BS_VERSION "2.2.0"
#define BS_DEFAULT_MODEL "poolside/laguna-s-2.1:free"
#define BS_OPENROUTER_BASE "https://openrouter.ai/api/v1"
#define BS_PEERD_DEFAULT_PORT 7473
#define BS_UPDATE_REPO "Balllvin/BS"

/* ---------- Growable byte buffer & bump arena ---------- */

typedef struct {
    char *data;
    size_t len;
    size_t cap;
} Buf;

typedef struct ArenaBlock {
    struct ArenaBlock *next;
    size_t used;
    size_t cap;
    unsigned char mem[];
} ArenaBlock;

typedef struct {
    ArenaBlock *head;
    size_t default_block;
} Arena;

void buf_init(Buf *b);
void buf_free(Buf *b);
void buf_clear(Buf *b);
void buf_reserve(Buf *b, size_t extra);
void buf_push(Buf *b, const void *p, size_t n);
void buf_push_c(Buf *b, char c);
void buf_puts(Buf *b, const char *s);
void buf_printf(Buf *b, const char *fmt, ...);
char *buf_take(Buf *b, size_t *out_len);

void arena_init(Arena *a, size_t block_size);
void arena_free(Arena *a);
void *arena_alloc(Arena *a, size_t sz);
char *arena_strdup(Arena *a, const char *s);
char *arena_strndup(Arena *a, const char *s, size_t n);

/* ---------- Compact JSON AST (Arena-allocated) ---------- */

typedef enum {
    J_NULL = 0,
    J_BOOL,
    J_NUM,
    J_STR,
    J_ARR,
    J_OBJ
} JsonKind;

typedef struct Json Json;

typedef struct {
    char *key;
    Json *val;
} JsonKV;

struct Json {
    JsonKind kind;
    union {
        bool b;
        double num;
        struct { char *s; size_t len; } str;
        struct { Json **items; size_t len; size_t cap; } arr;
        struct { JsonKV *items; size_t len; size_t cap; } obj;
    } u;
};

Json *json_parse(Arena *a, const char *s, size_t len, char *err, size_t err_cap);
Json *json_new_obj(Arena *a);
Json *json_new_arr(Arena *a);
Json *json_new_str(Arena *a, const char *s);
Json *json_new_strn(Arena *a, const char *s, size_t len);
Json *json_new_num(Arena *a, double n);
Json *json_new_bool(Arena *a, bool b);
Json *json_new_null(Arena *a);
Json *json_get(const Json *obj, const char *key);
const char *json_str(const Json *obj, const char *key, const char *def);
double json_num(const Json *obj, const char *key, double def);
int64_t json_i64(const Json *obj, const char *key, int64_t def);
bool json_bool(const Json *obj, const char *key, bool def);
void json_obj_set(Arena *a, Json *obj, const char *key, Json *val);
void json_obj_del(Json *obj, const char *key);
void json_arr_push(Arena *a, Json *arr, Json *val);
void json_escape_append(Buf *b, const char *s, size_t len);
void json_write(Buf *b, const Json *v);

/* ---------- Utilities & Crypto ---------- */

void sha256_bytes(const void *data, size_t len, uint8_t out[32]);
void sha256_hex(const void *data, size_t len, char out[65]);
int sha256_file_hex(const char *path, char out[65]);
void hex_encode(const uint8_t *in, size_t n, char *out);
bool hex_decode(const char *hex, uint8_t *out, size_t out_n);
bool ct_eq(const char *a, const char *b);
void b64_encode(const uint8_t *in, size_t n, Buf *out);
bool b64_decode(const char *in, size_t n, Buf *out);
void gen_uuid_v4(char out[37]);
void gen_random_hex(size_t bytes, char *out);
uint64_t now_ms(void);
void format_iso_utc(uint64_t ms, char out[32]);
int ensure_dir_p(const char *path, mode_t mode);
int write_atomic(const char *path, const void *data, size_t len, mode_t mode);
int read_file_buf(const char *path, size_t max_bytes, Buf *out);
void normalize_lexical_path(const char *in, char *out, size_t out_cap);
bool find_in_path(const char *name, char *out, size_t out_cap);
int set_file_mtime_ms(const char *path, uint64_t mtime_ms);
bool glob_match(const char *pat, const char *text);
void trim_ascii(char *s);
char *bs_strdup(const char *s);
void str_list_free(char **items, size_t n);

/* ---------- Zstd Frame Wrapper (lazy dlopen libzstd) ---------- */

#define ZSTD_FRAME_MAGIC 0xFD2FB528U

bool zstd_available(void);
int zstd_compress_frame(const void *src, size_t len, int level, Buf *out);
int zstd_decompress_all(const void *src, size_t len, Buf *out);
int zstd_read_frame0(const char *path, Buf *out_line);
typedef int (*zstd_line_cb)(const char *line, size_t len, void *ctx);
int zstd_stream_lines(const char *path, zstd_line_cb cb, void *ctx);
int zstd_rewrite_frame0(const char *path, const char *new_line, size_t new_len, Buf *out_bytes);

#endif
