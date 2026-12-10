#ifndef BS_AGENT_H
#define BS_AGENT_H

#include "bs_config.h"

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
typedef struct ScreenMgr ScreenMgr;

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
    volatile sig_atomic_t *bg_flag;
    char **session_allows;
    size_t n_session_allows;
    char *todos_json;
    McpClient **mcp_clients;
    size_t n_mcp_clients;
    McpTool *mcp_tools;
    size_t n_mcp_tools;
    bool owns_mcp;
    void *ptc_runner;
    BgJobTable *bg_jobs;
    ScreenMgr *screen_mgr;
    char last_screenshot[PATH_MAX];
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
    LLM_NO_IMAGE_INPUT,
    LLM_CONTEXT_EXCEEDED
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
    char active_token[128];
    char **history; /* pre-serialized JSON message objects */
    size_t n_history;
    size_t cap_history;
    uint64_t seq;
    uint64_t total_in;
    uint64_t total_out;
    double total_decode_tok;
    double total_decode_s;
    double avg_tok_s;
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
                      char *out_token, size_t tcap, char *out_via, size_t vcap);
void tunnel_mgr_close(void *mgr);

int update_cli(int argc, char **argv, const BsConfig *cfg);
void update_check_notice(const BsConfig *cfg, Buf *out_line);
int doctor_cli(const BsConfig *cfg, bool as_json);

int tui_run(AgentSession *s, const char *initial_prompt,
            const ImageAttachment *imgs, size_t n_imgs,
            bool no_alt_screen, bool no_mouse, bool ascii_only);

#endif
