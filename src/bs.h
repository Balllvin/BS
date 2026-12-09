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
#define BS_VERSION "2.1.1"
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

/* ---------- TLS + HTTP/1.1 (lazy dlopen libssl + libcrypto) ---------- */

typedef struct {
    int status;
    char *content_type;
    char *location;
    Buf body;
} HttpResponse;

typedef struct {
    const char *name;
    const char *value;
} HttpHeader;

typedef int (*http_chunk_cb)(const char *data, size_t len, void *ctx);
typedef int (*http_sse_cb)(const char *event_name, const char *data, size_t len, void *ctx);

bool tls_available(void);
void http_response_free(HttpResponse *r);
int http_request(const char *method, const char *url,
                 const HttpHeader *headers, size_t n_headers,
                 const void *body, size_t body_len,
                 const char *pin_fp_hex, int timeout_ms,
                 HttpResponse *out);
int http_stream_sse(const char *method, const char *url,
                    const HttpHeader *headers, size_t n_headers,
                    const void *body, size_t body_len,
                    const char *pin_fp_hex, int timeout_ms,
                    volatile sig_atomic_t *cancel_flag,
                    int *out_status, Buf *out_err_body,
                    http_sse_cb cb, void *ctx);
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
int bs_tls_accept_step(BsTlsConn *conn); /* 1=done, 0=again, -1=err */
ssize_t bs_tls_read(BsTlsConn *conn, void *buf, size_t len, int timeout_ms);
ssize_t bs_tls_write(BsTlsConn *conn, const void *buf, size_t len, int timeout_ms);
int bs_tls_pending(BsTlsConn *conn);
void bs_tls_free(BsTlsConn *conn);

/* ---------- Config, Modes, Providers, Keys, Models ---------- */

typedef enum {
    MODE_ASK = 0,
    MODE_PLAN,
    MODE_AUTO,
    MODE_DONT_ASK,
    MODE_ALWAYS_APPROVE
} ModeId;

typedef enum {
    SANDBOX_READ_ONLY = 0,
    SANDBOX_WORKSPACE_WRITE,
    SANDBOX_DANGER_FULL_ACCESS
} SandboxPreset;

typedef struct {
    char home[PATH_MAX];
    char bs_home[PATH_MAX];
    char harness_home[PATH_MAX];
    char config_file[PATH_MAX];
    char keys_file[PATH_MAX];
    char peer_tokens_file[PATH_MAX];
    char peerd_cert[PATH_MAX];
    char peerd_key[PATH_MAX];
    char model_cache[PATH_MAX];
    char update_cache[PATH_MAX];
    char session_titles[PATH_MAX];
    char logs_dir[PATH_MAX];
    char kv_cache[PATH_MAX];
    char kv_cache_splash[PATH_MAX];
} BsPaths;

typedef struct {
    char *name;
    char *base_url;
    char **models;
    size_t n_models;
    char *preset;
    char *key_env;
    char *api; /* "openai" or "anthropic-messages" */
    bool no_key;
    bool has_tunnel;
    char *tunnel_host;
    char *tunnel_remote_host;
    uint16_t tunnel_remote_port;
    uint16_t tunnel_local_port;
    HttpHeader *headers;
    size_t n_headers;
    /* per-model overrides stored as raw JSON strings for fast lookup */
    char *raw_json;
} ProviderConfig;

typedef struct {
    char *name;
    char *ssh;
    char *fallback_ssh;
    char *remote_home;
    char *peerd_url;
    char *peerd_fingerprint;
    bool auto_sync;
    uint64_t last_sync_at;
} PeerConfig;

typedef struct {
    char *name;
    char *kind; /* "stdio" or "http" */
    char *command;
    char **args;
    size_t n_args;
    HttpHeader *env;
    size_t n_env;
    char *url;
    HttpHeader *headers;
    size_t n_headers;
    bool enabled;
} McpServerConfig;

typedef struct {
    char *name;
    char *model;
    char *effort;
    char *note;
} SubagentOption;

typedef struct {
    char *provider;
    char *model;
    char *mode;
    char *effort;
    char **fallback_models;
    size_t n_fallback_models;
    bool has_explicit_fallback;
    char *vision_model;
    char *model_variant;
    char *subagent_model_mode;
    char *subagent_model;
    SubagentOption *subagent_model_opts;
    size_t n_subagent_model_opts;
    char *subagent_effort_mode;
    char *subagent_effort;
    SubagentOption *subagent_effort_opts;
    size_t n_subagent_effort_opts;
    ProviderConfig *providers;
    size_t n_providers;
    PeerConfig *peers;
    size_t n_peers;
    char **openrouter_models;
    size_t n_openrouter_models;
    bool agents_skills;
    size_t max_steps;
    size_t max_repeat_tool_calls;
    size_t max_subagents;
    size_t max_agents;
    uint64_t kv_cache_ttl;
    size_t compact_threshold;
    size_t auto_continue;
    bool update_check;
    char *update_channel;
    char *harness_mode;
    bool team;
    int web_tools; /* -1 unset, 0 false, 1 true */
    char *web_model;
    char *sandbox;
    bool tool_network;
    McpServerConfig *mcp_servers;
    size_t n_mcp_servers;
    char **allow_rules;
    size_t n_allow_rules;
    char **deny_rules;
    size_t n_deny_rules;
    char *rules;
    bool show_thinking;
    bool remember_tool_approvals;
    bool plan_mode;
    bool show_tips;
    char *default_selected_permission;
    uint64_t approval_key_window_ms;
    char *project_file;
    char *raw_user_json;
} BsConfig;

void bs_paths_get(BsPaths *out);
void bs_ensure_home(void);
void config_init_defaults(BsConfig *cfg);
void config_free(BsConfig *cfg);
int config_load(BsConfig *cfg, const char *cwd, bool include_project);
int config_save_user(const BsConfig *cfg);
int config_save_project(const BsConfig *cfg, const char *cwd);
int config_unset_project_key(const char *cwd, const char *cli_key);
void config_apply_env(BsConfig *cfg);
const ProviderConfig *config_find_provider(const BsConfig *cfg, const char *name);
const PeerConfig *config_find_peer(const BsConfig *cfg, const char *name);

ModeId parse_mode_id(const char *s, bool *ok);
const char *mode_id_name(ModeId m);
ModeId next_mode_id(ModeId m);
SandboxPreset resolve_sandbox_preset(const char *sandbox_str, ModeId mode, bool *strict_out);
const char *sandbox_preset_name(SandboxPreset p);
bool resolve_effort(const char *s, char *out, size_t cap);

char *get_api_key(const BsConfig *cfg, const char *provider);
int save_api_key(const char *provider, const char *key);
int remove_api_key(const char *provider, bool all);
void list_stored_key_providers(Buf *out);

const char *provider_preset_base(const char *name);
const char *provider_preset_env(const char *name);
const char *provider_preset_api(const char *name);

int setting_apply(BsConfig *cfg, const char *key, const char *val, bool is_project, Buf *err);
int setting_unset(BsConfig *cfg, const char *key, Buf *err);
void setting_show_all(const BsConfig *cfg, Buf *out);
int setting_get(const BsConfig *cfg, const char *key, Buf *out);

void split_model_target(const char *spec, const char *default_prov,
                        char *out_prov, size_t pcap, char *out_model, size_t mcap);
void wire_model_id(const char *provider, const char *model, const char *variant,
                   char *out, size_t cap);
bool is_localhost_provider(const BsConfig *cfg, const char *provider);
void display_model_id(const BsConfig *cfg, const char *provider, const char *model,
                      const char *variant, char *out, size_t cap);
bool resolve_localhost_model_alias(const BsConfig *cfg, const char *spec,
                                   char *out_prov, size_t pcap,
                                   char *out_model, size_t mcap);
void base_url_for_provider(const BsConfig *cfg, const char *provider, char *out, size_t cap);
size_t context_window_for(const BsConfig *cfg, const char *provider, const char *model);
size_t max_tokens_for(const BsConfig *cfg, const char *provider, const char *model);
bool model_supports_vision(const BsConfig *cfg, const char *provider, const char *model);
size_t model_reasoning_levels(const BsConfig *cfg, const char *provider, const char *model,
                              char out[][16], size_t max_out);
int fetch_openrouter_models(const char *key, bool free_only, bool vision_only, Buf *out_json);
void list_curated_models(bool include_live, bool vision_only, Buf *out);
typedef struct {
    char *provider;
    char *id;
    size_t ctx;
    bool vision;
    bool paid;
} CatalogModel;
void catalog_models_free(CatalogModel *items, size_t n);
void list_all_models(const BsConfig *cfg, const char *active_provider,
                     CatalogModel **out_items, size_t *out_n);
void sweep_kv_cache(uint64_t ttl_hours);

/* ---------- Guard & Sandbox ---------- */

typedef struct {
    bool is_destructive;
    bool needs_approval;
    bool needs_network;
    char reason[128];
} ShellAnalysis;

typedef struct {
    char **paths;
    size_t n_paths;
} HiddenPaths;

void shell_analyze(const char *cmd, ShellAnalysis *out);
bool matches_tool_rule(const char *rule, const char *tool, const char *arg, const char *cwd);
bool match_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd);
bool match_allow_rule_list(char *const *rules, size_t n_rules, const char *tool, const char *arg, const char *cwd);

void hidden_paths_build(const char *cwd, HiddenPaths *out);
void hidden_paths_free(HiddenPaths *hp);
bool hidden_paths_match(const HiddenPaths *hp, const char *path);
bool is_sensitive_env_name(const char *name);
char **build_sanitized_env(void);
void free_env_list(char **envp);
int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox,
                      bool allow_net, const HiddenPaths *hp,
                      int timeout_ms, volatile sig_atomic_t *cancel_flag,
                      Buf *out, int *out_exit);

/* ---------- Sessions (DSH v4 zstd + legacy jsonl) ---------- */

typedef struct {
    char id[80];
    char cwd[PATH_MAX];
    char file[PATH_MAX];
    char file_name[64];
    char title[256];
    char first_prompt[256];
    uint64_t mtime_ms;
    uint64_t size;
    size_t turns;
    bool is_subagent;
} SessionMeta;

void sessions_root(char *out, size_t cap);
void session_project_key(const char *cwd, char *out, size_t cap);
bool is_temp_project_key(const char *key);
int session_create_file(const char *id, const char *cwd, const char *provider,
                        const char *model, const char *mode_str,
                        const char *origin, const char *parent_id, size_t depth,
                        char *out_path, size_t path_cap);
int session_append_event(const char *session_file, uint64_t seq, const char *type,
                         const char *data_json);
int session_read_header(const char *session_file, Arena *a, Json **out_header);
int session_stream_events(const char *session_file, zstd_line_cb cb, void *ctx);
int session_reanchor_cwd(const char *session_file, const char *new_cwd, Buf *out_bytes);
int session_list(const char *filter_cwd, bool all_projects, size_t limit,
                 SessionMeta **out_items, size_t *out_n);
int session_find(const char *query, const char *cwd, SessionMeta *out);
int session_rename(const char *id, const char *title);
int session_delete(const char *id, const char *cwd);
int session_export(const char *id, const char *cwd, bool as_json, Buf *out);
int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out);
void bs_disk_usage_report(bool as_json, Buf *out);

/* ---------- Tools, MCP, PTC, Worktree ---------- */

typedef enum {
    APPROVE_ONCE = 0,
    APPROVE_ALWAYS,
    APPROVE_DENY
} ApprovalDecision;

typedef struct {
    const char *tool;
    const char *summary;
    const char *detail;
    bool is_network;
    bool is_escalation;
} ApprovalRequest;

typedef ApprovalDecision (*approval_fn)(const ApprovalRequest *req, void *ctx);

typedef struct {
    char *name;
    char *description;
    char *path;
} SkillInfo;

typedef struct {
    char *name;
    char *server;
    char *tool_name;
    char *description;
    char *schema_json;
} McpTool;

typedef struct McpClient McpClient;

typedef struct {
    char cwd[PATH_MAX];
    const BsConfig *cfg;
    ModeId mode;
    SandboxPreset sandbox;
    bool allow_net;
    HiddenPaths hidden;
    approval_fn approve_cb;
    void *approve_ctx;
    volatile sig_atomic_t *cancel_flag;
    char **session_allows;
    size_t n_session_allows;
    char *todos_json;
    McpClient **mcp_clients;
    size_t n_mcp_clients;
    McpTool *mcp_tools;
    size_t n_mcp_tools;
    bool owns_mcp;
    void *ptc_runner;
    bool web_enabled;
    int subagent_depth;
    char *session_id;
} ToolContext;

void builtin_tool_schemas(const ToolContext *ctx, bool include_ptc,
                          bool include_subagent, Buf *out_json_array);
int run_builtin_tool(ToolContext *ctx, const char *name, const char *args_json,
                     Buf *out, bool *out_declined);
int discover_skills(const char *cwd, bool include_agents_skills, SkillInfo **out, size_t *out_n);
void free_skills(SkillInfo *s, size_t n);

McpClient *mcp_connect(const McpServerConfig *cfg, int timeout_ms);
void mcp_disconnect(McpClient *c);
int mcp_list_tools(McpClient *c, const char *server_name, McpTool **out, size_t *out_n);
int mcp_call_tool(McpClient *c, const char *tool_name, const char *args_json, Buf *out);
void mcp_tools_free(McpTool *t, size_t n);
int mcp_cli(int argc, char **argv);

typedef int (*ptc_tool_dispatch_fn)(const char *name, const char *args_json, Buf *out, void *ctx);
void *ptc_start(const char *cwd, ptc_tool_dispatch_fn cb, void *cb_ctx);
int ptc_run(void *runner, const char *code, int timeout_ms, Buf *out);
void ptc_stop(void *runner);

int worktree_cli(int argc, char **argv);
int worktree_create_dir(const char *name, const char *ref, char *out_path, size_t cap);

/* ---------- LLM Streaming & Local Opt ---------- */

typedef enum {
    LLM_OK = 0,
    LLM_PAYMENT_REQUIRED,
    LLM_RATE_LIMITED,
    LLM_DAILY_FREE_LIMIT,
    LLM_AUTH_FAILED,
    LLM_MODEL_NOT_FOUND,
    LLM_PROVIDER_ERROR,
    LLM_MODEL_ERROR,
    LLM_ALL_MODELS_FAILED,
    LLM_MAX_STEPS,
    LLM_REPEATED_TOOL_CALL,
    LLM_INTERRUPTED,
    LLM_NO_IMAGE_INPUT
} LlmErrorCode;

typedef struct {
    double ttft_ms;
    double decode_tok_s;
    double cache_hit_pct;
    uint64_t prompt_tokens;
    uint64_t completion_tokens;
    uint64_t cached_tokens;
    uint64_t spec_accepted;
    uint64_t spec_proposed;
    bool has_stats;
} LiveStats;

typedef struct {
    char *id;
    char *name;
    char *arguments;
} ToolCall;

typedef struct {
    Buf text;
    Buf thinking;
    ToolCall *tool_calls;
    size_t n_tool_calls;
    char finish_reason[32];
    LiveStats stats;
    bool loop_broken;
    LlmErrorCode err_code;
    char err_msg[512];
} ChatResponse;

typedef void (*llm_delta_cb)(const char *kind, const char *delta,
                             const LiveStats *stats, void *ctx);

bool is_loopback_url(const char *url);
bool is_private_peer_url(const char *url);
const char *llm_error_code_str(LlmErrorCode c);
void chat_response_free(ChatResponse *r);
int llm_stream_chat(const BsConfig *cfg,
                    const char *provider, const char *model,
                    const char *base_url, const char *api_key,
                    const char *api_kind, const char *pin_fp,
                    const char *system_prompt,
                    char *const *history_json, size_t n_history,
                    const char *tools_json_array,
                    const char *effort, const char *variant,
                    volatile sig_atomic_t *cancel_flag,
                    llm_delta_cb delta_cb, void *delta_ctx,
                    ChatResponse *out);

/* ---------- Agent ---------- */

typedef struct {
    const char *kind; /* "delta", "thinking", "stats", "tool_start", "tool_end", "status", "error" */
    const char *text;
    const char *tool;
    const LiveStats *stats;
    bool ok;
} AgentUiEvent;

typedef void (*agent_event_cb)(const AgentUiEvent *ev, void *ctx);

typedef struct {
    char *path;
    char *mime;
    char *b64;
} ImageAttachment;

typedef struct {
    BsConfig cfg;
    ToolContext tctx;
    char provider[64];
    char model[160];
    char effort[32];
    char variant[16];
    char session_id[80];
    char session_file[PATH_MAX];
    char transport[64];
    char active_base_url[512];
    char active_pin[65];
    char **history; /* pre-serialized JSON message objects */
    size_t n_history;
    size_t cap_history;
    uint64_t seq;
    uint64_t total_in;
    uint64_t total_out;
    size_t turns;
    bool no_session;
    bool disable_web_search;
    char *extra_rules;
    char *allowed_tools_csv;
    char *disallowed_tools_csv;
    void *tunnel_mgr;
    agent_event_cb ev_cb;
    void *ev_ctx;
    LiveStats last_stats;
    bool any_declined;
} AgentSession;

int load_image_attachment(const char *path, ImageAttachment *out, char *err, size_t err_cap);
void image_attachment_free(ImageAttachment *img);
int agent_start(AgentSession *s, const BsConfig *cfg, const char *cwd,
                const char *resume_query, bool continue_latest, bool no_session);
void agent_refresh_route(AgentSession *s);
void agent_shutdown(AgentSession *s);
int agent_run_turn(AgentSession *s, const char *prompt,
                   const ImageAttachment *imgs, size_t n_imgs,
                   Buf *out_final, LlmErrorCode *out_code);
int agent_compact(AgentSession *s);

/* ---------- Peers, Peerd, Update, TUI ---------- */

int peerd_run(const char *bind_addr);
int peerd_print_cred(uint16_t port);
int peers_cli(int argc, char **argv);
void peers_status_summary(const BsConfig *cfg, Buf *out);
int peers_sync(const BsConfig *cfg, const char *peer_name, bool pull, bool push,
               const char *cwd_only, bool all_projects, uint64_t since_days,
               bool include_tmp, bool dry_run, bool as_json, Buf *out);
void *tunnel_mgr_open(const BsConfig *cfg, const char *provider,
                      char *out_url, size_t ucap, char *out_pin, size_t pcap,
                      char *out_via, size_t vcap);
void tunnel_mgr_close(void *mgr);

int update_cli(int argc, char **argv, const BsConfig *cfg);
void update_check_notice(const BsConfig *cfg, Buf *out_line);
int doctor_cli(const BsConfig *cfg, bool as_json);

int tui_run(AgentSession *s, const char *initial_prompt,
            const ImageAttachment *imgs, size_t n_imgs,
            bool no_alt_screen, bool no_mouse, bool ascii_only);

#endif
