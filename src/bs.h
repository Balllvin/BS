#ifndef BS_H
#define BS_H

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
#include <stddef.h>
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
#define BS_VERSION "3.0.2"
#define BS_DEFAULT_MODEL "poolside/laguna-s-2.1:free"
#define BS_OPENROUTER_BASE "https://openrouter.ai/api/v1"
#define BS_PEERD_DEFAULT_PORT 7473
#ifndef BS_UPDATE_REPO
#define BS_UPDATE_REPO "Balllvin/BS"
#endif
#define BS_COMPACT_TARGET_TOKENS 250000
#if defined(__APPLE__)
#define BS_OS_NAME "macos"
#elif defined(__linux__)
#define BS_OS_NAME "linux"
#else
#define BS_OS_NAME "unknown"
#endif

/* ---------- Growable Buffer & Bump Arena ---------- */
typedef struct { char *data; size_t len, cap; } Buf;
typedef struct ArenaBlock { struct ArenaBlock *next; size_t used, cap; unsigned char mem[]; } ArenaBlock;
typedef struct { ArenaBlock *head; size_t default_block; } Arena;

void buf_grow_slow(Buf *b, size_t extra);
void *arena_alloc_slow(Arena *a, size_t aligned);
void buf_printf(Buf *b, const char *fmt, ...);
char *buf_take(Buf *b, size_t *out_len);
void arena_init(Arena *a, size_t block_size);
void arena_free(Arena *a);
char *arena_strdup(Arena *a, const char *s);
char *arena_strndup(Arena *a, const char *s, size_t n);

static inline void buf_init(Buf *b) { if (b) *b = (Buf){0}; }
static inline void buf_free(Buf *b) { if (b) { free(b->data); *b = (Buf){0}; } }
static inline void buf_clear(Buf *b) { if (b) { b->len = 0; if (b->data) b->data[0] = '\0'; } }
static inline void buf_reserve(Buf *b, size_t extra) { if (b && !(extra <= b->cap && b->len + extra < b->cap)) buf_grow_slow(b, extra); }
static inline void buf_push(Buf *b, const void *p, size_t n) {
    if (!b || (n > 0 && !p)) return;
    buf_reserve(b, n);
    if (n > 0) memcpy(b->data + b->len, p, n);
    b->len += n; b->data[b->len] = '\0';
}
static inline void buf_push_c(Buf *b, char c) { if (b) { buf_reserve(b, 1); b->data[b->len++] = c; b->data[b->len] = '\0'; } }
static inline void buf_puts(Buf *b, const char *s) { if (b && s) buf_push(b, s, strlen(s)); }
static inline void *arena_alloc(Arena *a, size_t sz) {
    if (!a) return NULL;
    if (sz == 0) sz = 1;
    if (sz > SIZE_MAX - 7) abort();
    size_t aligned = (sz + 7) & ~(size_t)7;
    if (a->head && a->head->cap - a->head->used >= aligned) {
        void *ptr = a->head->mem + a->head->used; a->head->used += aligned; return ptr;
    }
    return arena_alloc_slow(a, aligned);
}
static inline void arena_reset(Arena *a) {
    if (!a || !a->head) return;
    for (ArenaBlock *b = a->head->next; b; ) { ArenaBlock *nx = b->next; free(b); b = nx; }
    a->head->next = NULL; a->head->used = 0;
}

/* ---------- Compact JSON AST (Arena + Hash Index) ---------- */
typedef enum { J_NULL = 0, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JsonKind;
typedef struct Json Json;
typedef struct { char *key; size_t klen; uint32_t khash; Json *val; } JsonKV;
struct Json {
    JsonKind kind;
    union {
        bool b; double num;
        struct { char *s; size_t len; } str;
        struct { Json **items; size_t len, cap; } arr;
        struct { JsonKV *items; size_t len, cap; uint32_t *buckets; size_t nbuckets; } obj;
    } u;
};

Json *json_parse(Arena *a, const char *s, size_t len, char *err, size_t err_cap);
Json *json_new_obj(Arena *a); Json *json_new_arr(Arena *a);
Json *json_new_str(Arena *a, const char *s); Json *json_new_strn(Arena *a, const char *s, size_t len);
Json *json_new_num(Arena *a, double n); Json *json_new_bool(Arena *a, bool b); Json *json_new_null(Arena *a);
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
Json *json_parse_file_obj(Arena *a, const char *path, size_t max_bytes);
static inline void bs_jstr_n(Buf *b, const char *s, size_t n) { buf_push_c(b, '"'); json_escape_append(b, s ? s : "", s ? n : 0); buf_push_c(b, '"'); }
static inline void bs_jstr(Buf *b, const char *s) { bs_jstr_n(b, s, s ? strlen(s) : 0); }
static inline void bs_jkv_str(Buf *b, bool comma, const char *k, const char *v) { if (comma) buf_push_c(b, ','); bs_jstr(b, k); buf_push_c(b, ':'); bs_jstr(b, v); }
static inline void bs_jstr_or_null(Buf *b, const char *s) { if (s && *s) bs_jstr(b, s); else buf_puts(b, "null"); }
static inline void buf_consume(Buf *b, size_t n) { if (!b || !b->data || !n) return; if (n >= b->len) { b->len = 0; b->data[0] = '\0'; return; } memmove(b->data, b->data + n, b->len - n); b->len -= n; b->data[b->len] = '\0'; }
static inline size_t bs_utf8_trunc_len(const char *s, size_t max_b) { if (!s) return 0; size_t n = strlen(s); if (n <= max_b) return n; for (n = max_b; n > 0 && ((unsigned char)s[n] & 0xC0U) == 0x80U; n--) {} return n; }
static inline bool bs_str_is_blank(const char *s, size_t n) { if (!s) return true; for (size_t i = 0; i < n; i++) if (!isspace((unsigned char)s[i])) return false; return true; }

/* ---------- Utilities, Crypto, Process, Zstd ---------- */
void sha256_bytes(const void *data, size_t len, uint8_t out[32]);
void sha256_hex(const void *data, size_t len, char out[65]);
int sha256_file_hex(const char *path, char out[65]);
void hex_encode(const uint8_t *in, size_t n, char *out);
bool hex_decode(const char *hex, uint8_t *out, size_t out_n);
bool ct_eq(const char *a, const char *b);
void b64_encode(const uint8_t *in, size_t n, Buf *out);
bool b64_decode(const char *in, size_t n, Buf *out);
void gen_uuid_v4(char out[37]); void gen_random_hex(size_t bytes, char *out);
uint64_t now_ms(void); uint64_t now_mono_ms(void); void format_iso_utc(uint64_t ms, char out[32]);
int bs_write_all_fd(int fd, const void *data, size_t len); bool bs_is_valid_utf8(const char *s, size_t len); int bs_hex_val(char c);
int ensure_dir_p(const char *path, mode_t mode);
int write_atomic(const char *path, const void *data, size_t len, mode_t mode);
int read_file_buf(const char *path, size_t max_bytes, Buf *out);
void normalize_lexical_path(const char *in, char *out, size_t out_cap);
bool find_in_path(const char *name, char *out, size_t out_cap);
int set_file_mtime_ms(const char *path, uint64_t mtime_ms);
bool glob_match(const char *pat, const char *text);
void trim_ascii(char *s); char *bs_strdup(const char *s); void str_list_free(char **items, size_t n);
const char *bs_memmem_ci(const char *hay, size_t hlen, const char *needle, size_t nlen);
static inline bool bs_fast_memmem_ci(const char *hay, size_t hlen, const char *needle, size_t nlen) { return bs_memmem_ci(hay, hlen, needle, nlen) != NULL; }
const char *bs_sniff_media_mime(const uint8_t *u, size_t n);

typedef struct { const char *key, *val; } BsEnvOverride;
char **bs_build_env_ov(const BsEnvOverride *ov, size_t n_ov);
void bs_free_env(char **envp);
int bs_run_argv(char *const argv[], char *const envp[], const char *cwd,
                int timeout_ms, size_t max_out, Buf *out_combined, int *out_exit);
void bs_kill_pid(pid_t pid, bool process_group); void bs_sleep_ms(int ms);

#define ZSTD_FRAME_MAGIC 0xFD2FB528U
bool zstd_available(void);
int zstd_compress_frame(const void *src, size_t len, int level, Buf *out);
int zstd_decompress_all(const void *src, size_t len, Buf *out);
int zstd_read_frame0(const char *path, Buf *out_line);
typedef int (*zstd_line_cb)(const char *line, size_t len, void *ctx);
int zstd_stream_lines(const char *path, zstd_line_cb cb, void *ctx);
int zstd_rewrite_frame0(const char *path, const char *new_line, size_t new_len, Buf *out_bytes);

/* ---------- TLS + HTTP/1.1 ---------- */
typedef struct { int status, retry_after_ms; char *content_type, *location, *mcp_session_id; Buf body; } HttpResponse;
typedef struct { const char *name, *value; } HttpHeader;
typedef int (*http_chunk_cb)(const char *data, size_t len, void *ctx);
typedef int (*http_sse_cb)(const char *event_name, const char *data, size_t len, void *ctx);

bool tls_available(void); void http_response_free(HttpResponse *r);
int http_request(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                 const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms, HttpResponse *out);
int http_stream_sse(const char *method, const char *url, const HttpHeader *headers, size_t n_headers,
                    const void *body, size_t body_len, const char *pin_fp_hex, int timeout_ms,
                    volatile sig_atomic_t *cancel_flag, int *out_status, int *out_retry_after_ms,
                    Buf *out_err_body, http_sse_cb cb, void *ctx);
int http_download_file(const char *url, const HttpHeader *headers, size_t n_headers,
                       const char *dest_path, int timeout_ms, uint64_t *out_bytes);
void http_pool_clear(void);

typedef struct BsTlsCtx BsTlsCtx;
typedef struct BsTlsConn BsTlsConn;
bool bs_tls_available(void);
int bs_tls_cert_fingerprint_pem(const char *cert_pem, char out_fp[65]);
BsTlsCtx *bs_tls_server_ctx_new(const char *cert_pem, const char *key_pem);
void bs_tls_server_ctx_free(BsTlsCtx *ctx);
BsTlsConn *bs_tls_server_accept(BsTlsCtx *ctx, int fd, int timeout_ms);
BsTlsConn *bs_tls_server_conn_new(BsTlsCtx *ctx, int fd);
int bs_tls_accept_step(BsTlsConn *conn);
ssize_t bs_tls_read(BsTlsConn *conn, void *buf, size_t len, int timeout_ms);
ssize_t bs_tls_write(BsTlsConn *conn, const void *buf, size_t len, int timeout_ms);
int bs_tls_pending(BsTlsConn *conn);
void bs_tls_free(BsTlsConn *conn);

/* ---------- Config, Modes, Providers, Keys, Models ---------- */
#define BS_OR_CACHE_MAX_BYTES (8U * 1024U * 1024U)
#define BS_CFG_MAX_BYTES      (4U * 1024U * 1024U)

typedef enum { MODE_ASK = 0, MODE_PLAN, MODE_AUTO, MODE_DONT_ASK, MODE_ALWAYS_APPROVE } ModeId;
typedef enum { SANDBOX_READ_ONLY = 0, SANDBOX_WORKSPACE_WRITE, SANDBOX_DANGER_FULL_ACCESS } SandboxPreset;

typedef struct {
    char home[PATH_MAX], bs_home[PATH_MAX], sessions_dir[PATH_MAX], config_file[PATH_MAX];
    char keys_file[PATH_MAX], peer_tokens_file[PATH_MAX], peerd_cert[PATH_MAX], peerd_key[PATH_MAX];
    char model_cache[PATH_MAX], update_cache[PATH_MAX], session_titles[PATH_MAX], logs_dir[PATH_MAX];
    char kv_cache[PATH_MAX], kv_cache_splash[PATH_MAX];
} BsPaths;

typedef struct {
    char *name, *base_url, **models, *preset, *key_env, *api, *tunnel_host, *tunnel_remote_host, *raw_json;
    size_t n_models, n_headers;
    bool no_key, has_tunnel;
    uint16_t tunnel_remote_port, tunnel_local_port;
    HttpHeader *headers;
} ProviderConfig;

typedef struct { char *name, *ssh, *fallback_ssh, *remote_home, *peerd_url, *peerd_fingerprint; bool auto_sync; uint64_t last_sync_at; } PeerConfig;
typedef struct { char *name, *kind, *command, **args, *url; size_t n_args, n_env, n_headers; HttpHeader *env, *headers; bool enabled; } McpServerConfig;
typedef struct { char *name, *model, *effort, *note; } SubagentOption;
typedef struct {
    char *name, *description, *protocol, *command, **args;
    char *ui_badge, *ui_color, *ui_reasoning, *plugin_dir, *lora;
    size_t n_args, n_env;
    HttpHeader *env;
    bool builtin, from_plugin_dir;
} HarnessConfig;

typedef struct {
    char *provider, *model, *mode, *effort, **fallback_models, *vision_model, *model_variant;
    char *subagent_model_mode, *subagent_model, *subagent_effort_mode, *subagent_effort;
    SubagentOption *subagent_model_opts, *subagent_effort_opts;
    size_t n_fallback_models, n_subagent_model_opts, n_subagent_effort_opts, n_providers, n_peers, n_openrouter_models, n_harnesses;
    bool has_explicit_fallback, harness_explicit, agents_skills, update_check, team, tool_network, show_thinking, remember_tool_approvals, plan_mode, show_tips, no_mcp;
    ProviderConfig *providers; PeerConfig *peers; HarnessConfig *harnesses; char **openrouter_models;
    size_t max_steps, max_repeat_tool_calls, max_subagents, max_agents, max_total_agents, compact_threshold, auto_continue, n_mcp_servers, n_allow_rules, n_deny_rules;
    uint64_t kv_cache_ttl, approval_key_window_ms;
    int web_tools;
    char *update_channel, *harness, *harness_mode, *reasoning_display, *web_model, *sandbox, **allow_rules, **deny_rules, *rules;
    char *default_selected_permission, *project_file, *raw_user_json, *remote_host, *lora_override;
    HttpHeader *harness_loras; size_t n_harness_loras;
    McpServerConfig *mcp_servers;
} BsConfig;

extern const char *const bs_cfg_efforts[8];
static inline bool bs_path_join2(char *dst, size_t cap, const char *a, const char *b) {
    if (!dst || !cap || !a || !b) return false;
    size_t al = strlen(a), bl = strlen(b);
    if (al && a[al - 1] == '/') al--;
    if (al + 1 + bl >= cap) { dst[0] = '\0'; return false; }
    memcpy(dst, a, al); dst[al] = '/'; memcpy(dst + al + 1, b, bl + 1); return true;
}
#define bs_cfg_path_join(dst, cap, a, b) ((void)bs_path_join2((dst), (cap), (a), (b)))
static inline bool bs_cfg_in3(const char *s, const char *a, const char *b, const char *c) {
    return !strcmp(s, a) || !strcmp(s, b) || (c && !strcmp(s, c));
}
static inline void bs_cfg_lower_trim(const char *in, char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "%s", in ? in : ""); trim_ascii(out);
    for (size_t i = 0; out[i]; i++) out[i] = (char)tolower((unsigned char)out[i]);
}

void bs_paths_get(BsPaths *out); void bs_ensure_home(void);
void config_init_defaults(BsConfig *cfg); void config_free(BsConfig *cfg);
int config_load(BsConfig *cfg, const char *cwd, bool include_project);
int config_save_user(const BsConfig *cfg); int config_save_project(const BsConfig *cfg, const char *cwd);
int config_unset_project_key(const char *cwd, const char *cli_key); void config_apply_env(BsConfig *cfg);
const ProviderConfig *config_find_provider(const BsConfig *cfg, const char *name);
const PeerConfig *config_find_peer(const BsConfig *cfg, const char *name);
int bs_cfg_write_json_file(const char *path, const Json *v, mode_t mode);

ModeId parse_mode_id(const char *s, bool *ok); const char *mode_id_name(ModeId m); ModeId next_mode_id(ModeId m);
SandboxPreset resolve_sandbox_preset(const char *sandbox_str, ModeId mode, bool *strict_out);
const char *sandbox_preset_name(SandboxPreset p); bool resolve_effort(const char *s, char *out, size_t cap);
char *get_api_key(const BsConfig *cfg, const char *provider);
int save_api_key(const char *provider, const char *key); int remove_api_key(const char *provider, bool all);
void list_stored_key_providers(Buf *out);
const char *provider_preset_base(const char *name); const char *provider_preset_env(const char *name);
const char *provider_preset_api(const char *name);
int setting_apply(BsConfig *cfg, const char *key, const char *val, bool is_project, Buf *err);
int setting_unset(BsConfig *cfg, const char *key, Buf *err);
void setting_show_all(const BsConfig *cfg, Buf *out); int setting_get(const BsConfig *cfg, const char *key, Buf *out);

const char *harness_canonical_name(const BsConfig *cfg, const char *raw);
const HarnessConfig *harness_find(const BsConfig *cfg, const char *name);
size_t harness_list_configs(const BsConfig *cfg, const HarnessConfig **out, size_t cap);
bool harness_resolve_oppi_ext(char *out_ext, size_t cap);
bool harness_resolve_cmd(const HarnessConfig *hc, char *out_bin, size_t bin_cap, char *out_hint, size_t hint_cap);
bool harness_probe(const HarnessConfig *hc, char *out_detail, size_t cap);
void harness_cfg_parse(const Json *obj, HarnessConfig **out, size_t *out_n);
Json *harness_cfg_to_json(Arena *a, const HarnessConfig *items, size_t n);
void harness_cfg_free(HarnessConfig *items, size_t n);
HarnessConfig *harness_cfg_clone(const HarnessConfig *src, size_t n);
void harness_discover_plugins(BsConfig *cfg);
int harness_color_ci(const char *color, int fallback_ci);
uint8_t harness_parse_reasoning(const char *s, bool allow_inherit, bool *ok);
const char *harness_reasoning_name(uint8_t mode);
int harness_init_cli(int argc, char **argv, const char *cwd);
int harness_test_cli(int argc, char **argv, const char *cwd);
int harness_lora_cli(int argc, char **argv, const char *cwd);
int harness_cli(int argc, char **argv, const char *cwd);
bool bs_lora_valid(const char *s);
const char *bs_model_base_root(const BsConfig *cfg, const char *provider, const char *model, char *out, size_t cap);
void bs_model_with_lora(const BsConfig *cfg, const char *provider, const char *base_model, const char *lora, char *out, size_t cap);
const char *bs_harness_find_lora_map(const BsConfig *cfg, const char *harness);
int bs_harness_set_lora_map(BsConfig *cfg, const char *harness, const char *adapter);
void bs_harness_loras_parse(BsConfig *cfg, const Json *obj);
void bs_harness_loras_merge_project(Arena *a, Json *proj, const Json *cj_hl, const Json *uj_hl);
int bs_harness_save_lora_project(const char *cwd, const char *harness, const char *adapter);
const char *bs_harness_resolve_lora_cfg(const BsConfig *cfg, const char *harness, const char *session_ovr);

void split_model_target(const char *spec, const char *default_prov, char *out_prov, size_t pcap, char *out_model, size_t mcap);
void wire_model_id(const char *provider, const char *model, const char *variant, char *out, size_t cap);
bool resolve_local_wire_model(const BsConfig *cfg, const char *provider, const char *model, char *out, size_t cap);
bool is_localhost_provider(const BsConfig *cfg, const char *provider);
void display_model_id(const BsConfig *cfg, const char *provider, const char *model, const char *variant, char *out, size_t cap);
bool resolve_localhost_model_alias(const BsConfig *cfg, const char *spec, char *out_prov, size_t pcap, char *out_model, size_t mcap);
void base_url_for_provider(const BsConfig *cfg, const char *provider, char *out, size_t cap);
size_t context_window_for(const BsConfig *cfg, const char *provider, const char *model);
size_t max_tokens_for(const BsConfig *cfg, const char *provider, const char *model);
bool model_supports_vision(const BsConfig *cfg, const char *provider, const char *model);
bool model_supports_pdf(const BsConfig *cfg, const char *provider, const char *model);
size_t model_reasoning_levels(const BsConfig *cfg, const char *provider, const char *model, char out[][16], size_t max_out);
int fetch_openrouter_models(const char *key, bool free_only, bool vision_only, Buf *out_json);
void list_curated_models(bool include_live, bool vision_only, Buf *out);
typedef struct { char *provider, *id; size_t ctx; bool vision, pdf, paid; } CatalogModel;
void catalog_models_free(CatalogModel *items, size_t n);
void list_all_models(const BsConfig *cfg, const char *active_provider, CatalogModel **out_items, size_t *out_n);
void sweep_kv_cache(uint64_t ttl_hours);

/* ---------- Guard, Sandbox, Sessions & Net Internal ---------- */
typedef struct { bool is_destructive, needs_approval, needs_network; char reason[128]; } ShellAnalysis;
typedef struct { char **paths; size_t n_paths; } HiddenPaths;
void shell_analyze(const char *cmd, ShellAnalysis *out);
bool matches_tool_rule(const char *rule, const char *tool, const char *arg, const char *cwd);
bool match_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd);
bool match_allow_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd);
void hidden_paths_build(const char *cwd, HiddenPaths *out); void hidden_paths_free(HiddenPaths *hp);
bool hidden_paths_match(const HiddenPaths *hp, const char *path);
bool is_sensitive_env_name(const char *name); char **build_sanitized_env(void); void free_env_list(char **envp);

typedef struct BgJobTable BgJobTable;
int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox, bool allow_net,
                      const HiddenPaths *hp, int timeout_ms, volatile sig_atomic_t *cancel_flag, Buf *out, int *out_exit);
int run_sandboxed_cmd_bg(const char *cmd, const char *cwd, SandboxPreset sandbox, bool allow_net,
                         const HiddenPaths *hp, int timeout_ms, volatile sig_atomic_t *cancel_flag,
                         volatile sig_atomic_t *bg_flag, BgJobTable *bg_jobs, bool *out_backgrounded,
                         char *out_bg_id, size_t bg_id_cap, Buf *out, int *out_exit);

typedef struct {
    char id[80], cwd[PATH_MAX], file[PATH_MAX], file_name[64], title[256], first_prompt[256];
    uint64_t mtime_ms, size; size_t turns; bool is_subagent;
} SessionMeta;
#define MAX_PROJ_BODY 251
#define TRACE_IDX_BYTES 16
typedef bool (*bs_sess_proj_dir_cb)(const char *proj_dir, void *ctx);

void sessions_root(char *out, size_t cap); void session_project_key(const char *cwd, char *out, size_t cap);
bool is_temp_project_key(const char *key);
int session_create_file(const char *id, const char *cwd, const char *provider, const char *model,
                        const char *mode_str, const char *origin, const char *parent_id, size_t depth,
                        char *out_path, size_t path_cap);
int session_append_event(const char *session_file, uint64_t seq, const char *type, const char *data_json);
int session_read_header(const char *session_file, Arena *a, Json **out_header);
int session_stream_events(const char *session_file, zstd_line_cb cb, void *ctx);
int session_reanchor_cwd(const char *session_file, const char *new_cwd, Buf *out_bytes);
int session_list(const char *filter_cwd, bool all_projects, size_t limit, SessionMeta **out_items, size_t *out_n);
int session_find(const char *query, const char *cwd, SessionMeta *out);
int session_rename(const char *id, const char *title); int session_delete(const char *id, const char *cwd);
int session_export(const char *id, const char *cwd, bool as_json, Buf *out);
int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out);
void bs_disk_usage_report(bool as_json, Buf *out);
int session_search_messages(const char *cwd, const char *active_session_file, const char *active_session_id,
                            char *const *mem_history, size_t n_mem_history, const char *query, const char *scope,
                            const char *session_filter, const char *role_filter, int64_t around_index,
                            size_t context, size_t limit, bool all_projects, Buf *out_json);
void bs_sess_norm_path(const char *in, char *out, size_t cap); bool bs_sess_valid_id(const char *id);
uint64_t bs_sess_stat_mtime_ms(const struct stat *st);
void bs_sess_utf8_copy_trunc(char *dst, size_t cap, const char *src, size_t max_chars);
void bs_sess_each_project_dir(const char *root, const char *cwd, bs_sess_proj_dir_cb cb, void *ctx);
bool bs_sess_find_best_log(const char *dir, Buf *out_path, char *out_name, size_t name_cap);
static inline int bs_sess_resolve(const char *id, const char *cwd, SessionMeta *out) { return session_find((id && *id) ? id : "last", cwd, out); }
void bs_sess_text_of_json(const Json *c, Buf *out); Json *bs_sess_load_titles_obj(Arena *a);
bool bs_sess_build_meta_from_cand(const char *file_path, const char *file_name, uint64_t mtime_ms, uint64_t size,
                                  const Json *titles_obj, SessionMeta *out);
bool bs_sess_find_dir_by_id(const char *id, const char *cwd, char *out_dir, size_t cap);

#define NET_HTTP_POOL_IDLE_TTL_MS 90000ULL
#define NET_HTTP_MAX_BODY_BYTES   (16U * 1024U * 1024U)
#define NET_HTTP_MAX_HEADER_BYTES (64U * 1024U)
#define NET_HTTP_DEFAULT_TO_MS    30000
#define NET_HTTP_MAX_REDIRECTS    5
#define PEERD_MAX_CONNS           32
#define PEERD_IO_BUF              16384
#define PEERD_MAX_BODY            (16U * 1024U * 1024U)
#define PEERD_MAX_PROXY_BODY      (128U * 1024U * 1024U)
#define PEERD_CACHE_CAP           256

typedef struct { int fd; void *ssl; bool from_pool, keep_alive; char key[512]; } NetHttpConn;
bool net_normalize_pin_hex(const char *pin, char out[65]);
int net_remaining_ms(uint64_t dl, bool has_dl);
int net_poll_fd_dl(int fd, short events, uint64_t dl, bool has_dl, volatile sig_atomic_t *cancel);
int net_io_write_all_c(int fd, void *ssl, const void *buf, size_t len, int timeout_ms, volatile sig_atomic_t *cancel);
ssize_t net_io_read_some(int fd, void *ssl, void *buf, size_t cap, int timeout_ms, volatile sig_atomic_t *cancel);
int net_conn_open_c(const char *host, uint16_t port, bool is_https, const char *pin_norm, int timeout_ms, volatile sig_atomic_t *cancel, NetHttpConn *out);
void net_conn_close(NetHttpConn *c); void net_pool_release(NetHttpConn *c);
void net_set_tcp_keepalive(int fd);

typedef struct { char token[128], fp[65], url[256]; } PeerCred;
typedef struct { uint16_t port; char **models; size_t n_models; } PeerSrv;
typedef struct {
    bool reachable; char target[260], transport[32], os[32], arch[32], version[64], home[PATH_MAX], err[256];
    uint64_t latency_ms; PeerSrv *srvs; size_t n_srvs;
} PeerProbe;
bool peers_valid_peer_name(const char *s); bool peers_valid_ssh_host(const char *s);
int peers_run_proc_io(char *const argv[], const void *in_d, size_t in_l, int to_ms, Buf *out, Buf *err_b);
size_t peers_ssh_targets(const BsConfig *cfg, const char *name, const PeerConfig *peer, const char *out[2]);
int peers_run_ssh(const char *const *targets, size_t nt, const char *rcmd, const void *in_d, size_t in_l,
                  int to_ms, char matched[128], Buf *out, Buf *err_b);
bool peers_resolve_cred(const char *name, const PeerConfig *peer, PeerCred *out);
int peers_peerd_http(const PeerCred *c, const char *m, const char *path, const void *b, size_t bl, int to, HttpResponse *r);
Json *peers_peerd_json(const PeerCred *c, const char *m, const char *p, const void *b, size_t bl, int to, Arena *a);
bool peers_peerd_ok(const PeerCred *c, const char *m, const char *p, const void *b, size_t bl, int to);
void peers_free_probe(PeerProbe *pr); void peers_probe_peer(const BsConfig *cfg, const char *name, const PeerConfig *peer, PeerProbe *pr);
int peers_install_daemon(uint16_t port, Buf *msg); int peers_pair_peerd(const char *peer_name, uint16_t port, Buf *msg);
int peerd_set_nb_cloexec(int fd); int peerd_connect_loopback_nb(uint16_t port, int *out_rc);
int peerd_bind_listen(const char *bind_addr, Buf *out_disp);
int peerd_ensure_creds(char out_tok[65], char out_fp[65], Buf *cert_pem, Buf *key_pem);

#endif
