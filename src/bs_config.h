#ifndef BS_CONFIG_H
#define BS_CONFIG_H

#include "bs_net.h"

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
bool resolve_local_wire_model(const BsConfig *cfg, const char *provider, const char *model,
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
bool model_supports_pdf(const BsConfig *cfg, const char *provider, const char *model);
size_t model_reasoning_levels(const BsConfig *cfg, const char *provider, const char *model,
                              char out[][16], size_t max_out);
int fetch_openrouter_models(const char *key, bool free_only, bool vision_only, Buf *out_json);
void list_curated_models(bool include_live, bool vision_only, Buf *out);
typedef struct {
    char *provider;
    char *id;
    size_t ctx;
    bool vision;
    bool pdf;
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

typedef struct BgJobTable BgJobTable;
int run_sandboxed_cmd(const char *cmd, const char *cwd, SandboxPreset sandbox,
                      bool allow_net, const HiddenPaths *hp,
                      int timeout_ms, volatile sig_atomic_t *cancel_flag,
                      Buf *out, int *out_exit);
int run_sandboxed_cmd_bg(const char *cmd, const char *cwd, SandboxPreset sandbox,
                         bool allow_net, const HiddenPaths *hp,
                         int timeout_ms, volatile sig_atomic_t *cancel_flag,
                         volatile sig_atomic_t *bg_flag, BgJobTable *bg_jobs,
                         bool *out_backgrounded, char *out_bg_id, size_t bg_id_cap,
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

#endif
