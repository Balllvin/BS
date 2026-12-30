#ifndef BS_AGENT_H
#define BS_AGENT_H

#include "bs.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <termios.h>

/* ---------- Tools, Guard, BgJobs, Screen, MCP, PTC ---------- */
#define PTC_DEF_TIMEOUT_MS 120000
#define PTC_MAX_CALLS      256
#define PTC_CALLS_PER_MIN  1024
#define PTC_OUT_CAP        65536
#define GUARD_MAX_DEPTH    12
#define GUARD_DYN_MARK     "\x01dyn\x01"
#define BS_SANDBOX_MAX_OUTPUT (32U * 1024U)
#define BG_DEFAULT_TAIL_BYTES 8192U
#define BG_MAX_TAIL_BYTES     65536U
#define BG_DEFAULT_WAIT_MS    30000
#define BG_MAX_WAIT_MS        300000
#define BG_POLL_STEP_MS       25
#define BG_KILL_GRACE_MS      200
#define SCREEN_ROOT_DIR          "/tmp/bscode-screens"
#define SCREEN_DEF_WIDTH         1280
#define SCREEN_DEF_HEIGHT        800
#define SCREEN_DEF_IDLE_SEC      300
#define SCREEN_DEF_MAX_LIFE_SEC  1800
#define SCREEN_CMD_TIMEOUT_MS    15000
#define SCREEN_LAUNCH_TIMEOUT_MS 30000

typedef enum { APPROVE_ONCE = 0, APPROVE_ALWAYS, APPROVE_DENY } ApprovalDecision;
typedef struct { const char *tool, *summary, *detail; bool is_network, is_escalation; } ApprovalRequest;
typedef ApprovalDecision (*approval_fn)(const ApprovalRequest *req, void *ctx);
typedef bool (*bs_sub_wake_fn)(void *ctx, const char *id, bool *out_known);

typedef struct { char *name, *description, *path; } SkillInfo;
typedef struct { char *name, *server, *tool_name, *description, *schema_json; } McpTool;
typedef struct McpClient McpClient;
typedef struct ScreenMgr ScreenMgr;

typedef struct {
    char cwd[PATH_MAX], last_screenshot[PATH_MAX], *todos_json, *session_id;
    const BsConfig *cfg; ModeId mode; SandboxPreset sandbox; HiddenPaths hidden;
    approval_fn approve_cb; void *approve_ctx;
    volatile sig_atomic_t *cancel_flag, *bg_flag;
    char **session_allows; size_t n_session_allows, n_mcp_clients, n_mcp_tools, n_history;
    McpClient **mcp_clients; McpTool *mcp_tools; bool allow_net, owns_mcp, web_enabled;
    void *ptc_runner; BgJobTable *bg_jobs; ScreenMgr *screen_mgr; bool ptc_state_lost;
    int subagent_depth; const char *session_file; char *const *history;
    bs_sub_wake_fn sub_wake_cb; void *sub_wake_ctx;
} ToolContext;

void builtin_tool_schemas(const ToolContext *ctx, bool include_ptc, bool include_subagent, Buf *out_json_array);
int run_builtin_tool(ToolContext *ctx, const char *name, const char *args_json, Buf *out, bool *out_declined);
int discover_skills(const char *cwd, bool include_agents_skills, SkillInfo **out, size_t *out_n);
void free_skills(SkillInfo *s, size_t n);
int tools_resolve_and_check(const ToolContext *ctx, const char *raw, char *abs_out, size_t cap, Buf *out);
const char *tools_rel_or_abs(const ToolContext *ctx, const char *abs_p);
int tools_check_deny(const ToolContext *ctx, const char *tool, const char *arg, Buf *out);
int tools_authorize(ToolContext *ctx, const char *tool, const char *arg, const char *summary, const char *detail,
                    bool is_net, bool is_edit, bool is_esc, bool force_approval, Buf *out, bool *out_declined);
int tools_read(ToolContext *ctx, const Json *args, Buf *out);
int tools_write(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_edit(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_apply_patch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_glob(ToolContext *ctx, const Json *args, Buf *out);
int tools_grep(ToolContext *ctx, const Json *args, Buf *out);
int tools_list_dir(ToolContext *ctx, const Json *args, Buf *out);
int tools_run_code(ToolContext *ctx, const Json *args, Buf *out);

McpClient *mcp_connect(const McpServerConfig *cfg, int timeout_ms); void mcp_disconnect(McpClient *c);
int mcp_list_tools(McpClient *c, const char *server_name, McpTool **out, size_t *out_n);
int mcp_call_tool(McpClient *c, const char *tool_name, const char *args_json, Buf *out);
void mcp_tools_free(McpTool *t, size_t n); int mcp_cli(int argc, char **argv);

typedef int (*ptc_tool_dispatch_fn)(const char *name, const char *args_json, Buf *out, void *ctx);
void *ptc_start(const char *cwd, ptc_tool_dispatch_fn cb, void *cb_ctx);
const char *ptc_runner_cwd(const void *runner); bool ptc_runner_has_state(const void *runner); bool ptc_take_state_lost(ToolContext *ctx);
int ptc_run_ex(void *runner, const char *code, int timeout_ms, int max_calls, volatile sig_atomic_t *cancel_flag, Buf *out);
int ptc_run_c(void *runner, const char *code, int timeout_ms, volatile sig_atomic_t *cancel_flag, Buf *out);
int ptc_run_for_ctx(ToolContext *ctx, const char *code, int timeout_ms, ptc_tool_dispatch_fn cb, void *cb_ctx, Buf *out); void ptc_stop(void *runner);
int worktree_cli(int argc, char **argv); int worktree_create_dir(const char *name, const char *ref, char *out_path, size_t cap);

typedef struct { char **items; size_t len, cap; } StrVec;
typedef struct { StrVec words, redirects, heredocs, herestrings; bool piped_into; } LexCmd;
typedef struct { LexCmd *cmds; size_t n_cmds, cap_cmds; StrVec inner, unknowns; } LexResult;
typedef struct { ShellAnalysis *out; int reason_prio; } AnalysisState;
void *guard_vec_grow(void *p, size_t *cap, size_t elem_sz, size_t init_cap);
void guard_sv_push_n(StrVec *v, const char *s, size_t len); void guard_sv_push(StrVec *v, const char *s);
void guard_sv_free(StrVec *v); void guard_lex_script(const char *src, LexResult *out);
void guard_lex_result_free(LexResult *r); char *guard_join_words_replace_dyn(char *const *words, size_t n, const char *dyn_repl);
const char *guard_path_base(const char *w); bool guard_has_dyn(const char *s);
bool guard_is_ident_start(char c); bool guard_is_word_ch(char c);
bool guard_in_strv(const char *s, const char *const *v); bool guard_in_words(const char *s, const char *words);
const char *guard_first_arg_words(char *const *args, size_t n, const char *words);
bool guard_any_arg_prefix(char *const *args, size_t n, const char *pfx);
bool guard_has_short_flag(char *const *args, size_t n, char ch);
bool guard_is_assign(const char *s, bool shell_ok); bool guard_is_valued_eq_opt(const char *s);
bool guard_is_alpha_c_opt(const char *s, bool last_only); bool guard_is_mkfs_cmd(const char *s);
bool guard_is_rsync_remote(const char *s); bool guard_code_has_delete(const char *s);
bool guard_code_has_spawn(const char *s); bool guard_code_has_net(const char *s);
bool guard_has_fork_bomb(const char *src);

typedef struct {
    BgJobTable *tbl; char id[32], *cmd, log_path[256]; pid_t pid, pgid; int out_fd, log_fd, exit_code;
    uint64_t started_ms, finished_ms; size_t output_bytes; bool done, thread_started; pthread_t thread;
} BgJob;
struct BgJobTable { pthread_mutex_t mu; pthread_cond_t cv; BgJob **jobs; size_t len, cap, next_id; };
BgJobTable *bg_jobs_new(void); void bg_jobs_free(BgJobTable *tbl); size_t bg_active_count(BgJobTable *tbl);
int bg_adopt_running_child(BgJobTable *tbl, pid_t pid, pid_t pgid, int out_fd, const char *cmd,
                           const char *captured, size_t captured_len, char *out_id, size_t id_cap);
int bg_spawn_argv(BgJobTable *tbl, const char *prog, char *const argv[], const char *cwd,
                  const char *display_cmd, char *out_id, size_t id_cap, Buf *err_out);
int bg_spawn_cmd(BgJobTable *tbl, const char *cmd, const char *cwd, SandboxPreset sandbox,
                 bool allow_net, const HiddenPaths *hp, char *out_id, size_t id_cap, Buf *err_out);
int bg_job_tool_exec_ex(BgJobTable *tbl, const char *args_json, volatile sig_atomic_t *cancel_flag, volatile sig_atomic_t *bg_flag, bs_sub_wake_fn wake_cb, void *wake_ctx, Buf *out);
int timer_tool_exec_ex(BgJobTable *tbl, const char *args_json, volatile sig_atomic_t *cancel_flag, volatile sig_atomic_t *bg_flag, bs_sub_wake_fn wake_cb, void *wake_ctx, Buf *out);
static inline int bg_job_tool_exec(BgJobTable *tbl, const char *a, volatile sig_atomic_t *cf, Buf *out) { return bg_job_tool_exec_ex(tbl, a, cf, NULL, NULL, NULL, out); }
static inline int timer_tool_exec(BgJobTable *tbl, const char *a, volatile sig_atomic_t *cf, Buf *out) { return timer_tool_exec_ex(tbl, a, cf, NULL, NULL, NULL, out); }

typedef struct {
    char id[64], state_dir[PATH_MAX]; int width, height, idle_timeout_sec, max_lifetime_sec, in_flight;
    uint64_t created_ms, last_used_ms, shot_seq; bool closing;
#ifdef __linux__
    pid_t sway_pid, *child_pids; size_t n_child_pids, cap_child_pids; char wayland_display[128], swaysock[PATH_MAX];
#endif
#ifdef __APPLE__
    pid_t target_pid, *owned_pids; uint64_t target_window_id; char target_app[256];
    size_t n_owned_pids, cap_owned_pids; bool cua_available;
#endif
} ScreenSession;
struct ScreenMgr {
    pthread_mutex_t mu; pthread_cond_t stop_cond, state_cond; pthread_t watchdog;
    bool watchdog_started, stopping; uint64_t next_seq; ScreenSession **screens; size_t n_screens, cap_screens;
};
ScreenMgr *screen_mgr_new(void); void screen_mgr_free(ScreenMgr *mgr);
int screen_tool_exec(ScreenMgr *mgr, const char *args_json, const char *cwd, Buf *out, char *out_screenshot_path, size_t ss_cap);
int user_tiles_tool_exec(const char *args_json, Buf *out);
int screen_json_err(Buf *out, const char *fmt, ...); bool screen_valid_ident(const char *s, size_t max_len);
void screen_rm_state_dir(const char *state_dir); size_t screen_split_hotkey(const Json *args, char tokens[][32], size_t max_tokens);
const char *screen_json_str_any(const Json *obj, const char *k1, const char *k2, const char *def);
bool screen_json_has_num(const Json *obj, const char *key, double *out_val);
#ifdef __linux__
int screen_linux_create(ScreenSession *s, Buf *out); void screen_linux_teardown(ScreenSession *s);
int screen_linux_action(ScreenMgr *mgr, ScreenSession *s, const char *action, const Json *args, const char *cwd,
                        Buf *out, char *out_ss_path, size_t ss_cap);
#endif
#ifdef __APPLE__
bool screen_macos_find_cua(char *out, size_t cap);
int screen_macos_cua_call(const char *tool, const Json *payload, const char *ss_out_file, int timeout_ms, Buf *raw_out, Buf *err_out);
int screen_macos_create(ScreenSession *s, const Json *args, const char *cwd, Buf *out); void screen_macos_teardown(ScreenSession *s);
int screen_macos_action(ScreenMgr *mgr, ScreenSession *s, const char *action, const Json *args, Buf *out, char *out_ss_path, size_t ss_cap);
#endif

/* ---------- LLM Streaming ---------- */
typedef enum {
    LLM_OK = 0, LLM_PAYMENT_REQUIRED, LLM_RATE_LIMITED, LLM_DAILY_FREE_LIMIT, LLM_AUTH_FAILED,
    LLM_MODEL_NOT_FOUND, LLM_PROVIDER_ERROR, LLM_MODEL_ERROR, LLM_ALL_MODELS_FAILED, LLM_MAX_STEPS,
    LLM_REPEATED_TOOL_CALL, LLM_INTERRUPTED, LLM_NO_IMAGE_INPUT, LLM_CONTEXT_EXCEEDED, LLM_INVALID_TOOL_ARGS, LLM_COMPACTION_LIVELOCK
} LlmErrorCode;
typedef struct { double ttft_ms, decode_tok_s, cache_hit_pct, total_ms; uint64_t prompt_tokens, completion_tokens, cached_tokens, spec_accepted, spec_proposed, dory_routed_loops; bool has_stats; } LiveStats;
typedef struct { char *id, *name, *arguments; } ToolCall;
typedef struct { Buf text, thinking; ToolCall *tool_calls; size_t n_tool_calls; char finish_reason[32], err_msg[512]; LiveStats stats; bool loop_broken; LlmErrorCode err_code; int http_status, retry_after_ms; } ChatResponse;
typedef void (*llm_delta_cb)(const char *kind, const char *delta, const LiveStats *stats, void *ctx);

bool is_loopback_url(const char *url); bool is_private_peer_url(const char *url);
const char *llm_error_code_str(LlmErrorCode c); void chat_response_free(ChatResponse *r);
int llm_stream_chat(const BsConfig *cfg, const char *provider, const char *model, const char *base_url,
                    const char *api_key, const char *api_kind, const char *pin_fp, const char *system_prompt,
                    char *const *history_json, size_t n_history, const char *tools_json_array, const char *effort,
                    const char *variant, volatile sig_atomic_t *cancel_flag, llm_delta_cb delta_cb, void *delta_ctx, ChatResponse *out);
int llm_stream_chat_ex(const BsConfig *cfg, const char *provider, const char *model, const char *base_url,
                       const char *api_key, const char *api_kind, const char *pin_fp, const char *system_prompt,
                       char *const *history_json, size_t n_history, const char *tools_json_array, const char *effort,
                       const char *variant, volatile sig_atomic_t *cancel_flag, llm_delta_cb delta_cb, void *delta_ctx,
                       bool is_subagent, ChatResponse *out);

/* ---------- Agent & Compaction ---------- */
#define BS_COMPACT_LIVELOCK (-2)
#define BS_COMPACT_MIN_HEADROOM 4096U
#define BS_LIVENESS_K 3U
#define BS_LIVENESS_Q_MAX (3U * BS_LIVENESS_K)
typedef struct { uint64_t *slots; size_t len, cap; } BsHashSet64;
typedef struct { uint32_t compact_epoch, last_progress_epoch, consec_compactions; bool did_agent_step, tripped; BsHashSet64 seen_lines, seen_effects, seen_call_ids; } LivenessGov;
typedef struct { const char *kind, *text, *tool; const LiveStats *stats; bool ok; } AgentUiEvent;
typedef void (*agent_event_cb)(const AgentUiEvent *ev, void *ctx);
typedef struct { char *path, *mime, *b64; } ImageAttachment;
typedef struct AgentSession AgentSession;
typedef enum { HARNESS_PROTO_NATIVE = 0, HARNESS_PROTO_PI_RPC, HARNESS_PROTO_CODEX_RPC, HARNESS_PROTO_JSONL } HarnessProto;
typedef enum { REASONING_INHERIT = 0, REASONING_COLLAPSED, REASONING_EXPANDED, REASONING_STATUS, REASONING_DRAWER, REASONING_HIDDEN } ReasoningMode;
typedef struct {
    const char *name; HarnessProto proto;
    int (*run_turn)(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code);
    int (*compact)(AgentSession *s); void (*on_config_change)(AgentSession *s); void (*shutdown)(AgentSession *s);
} BsHarnessOps;
typedef struct { pid_t pid; int stdin_fd, stdout_fd, stderr_fd; char *rbuf; size_t rcap, rpos, rlen; char stderr_tail[4096]; size_t stderr_len; } BsProc;
struct AgentSession {
    BsConfig cfg; ToolContext tctx;
    char provider[64], model[160], effort[32], variant[16], harness[64], session_id[80], session_file[PATH_MAX], transport[64];
    char active_base_url[512], active_pin[65], active_token[128], last_err[512];
    char active_lora[64], effective_model[192], lora_override[64];
    char **history, *cached_key_prov, *cached_key_val, *extra_rules, *allowed_tools_csv, *disallowed_tools_csv;
    size_t n_history, cap_history, history_bytes, sanitized_up_to, turns;
    uint64_t seq, total_in, total_out, total_cached; double total_decode_tok, total_decode_s, avg_tok_s, total_ttft_ms, avg_ttft_ms; size_t n_ttft;
    bool no_session, disable_web_search, any_declined, resumed_interrupted; char harness_badge[32]; uint8_t harness_proto, harness_color, harness_reasoning; size_t steps_since_todo, prompt_floor_tokens;
    LivenessGov liveness; void *tunnel_mgr, *sub_pool, *harness_rt, *ev_ctx; agent_event_cb ev_cb; LiveStats last_stats;
};

int load_image_attachment(const char *path, ImageAttachment *out, char *err, size_t err_cap);
void image_attachment_free(ImageAttachment *img);
int agent_start(AgentSession *s, const BsConfig *cfg, const char *cwd, const char *resume_query, bool continue_latest, bool no_session);
void agent_refresh_route(AgentSession *s); void agent_shutdown(AgentSession *s);
int agent_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code);
int agent_compact(AgentSession *s);
int bs_native_run_turn(AgentSession *s, const char *prompt, const ImageAttachment *imgs, size_t n_imgs, Buf *out_final, LlmErrorCode *out_code);
int bs_native_compact(AgentSession *s);
extern const BsHarnessOps bs_harness_native_ops, bs_harness_pi_ops, bs_harness_codex_ops, bs_harness_plugin_ops;
const BsHarnessOps *harness_ops_for(const BsConfig *cfg, const char *name);
int agent_set_harness(AgentSession *s, const char *name); void bs_harness_cache_ui(AgentSession *s);
const char *bs_harness_resolve_lora(const AgentSession *s);
void harness_on_config_change(AgentSession *s); void harness_shutdown(AgentSession *s);
char **bs_harness_build_env(const AgentSession *s, const HarnessConfig *hc, const char *ek, const char *ev);
size_t bs_harness_begin_turn(AgentSession *s, const char *prompt);
void bs_harness_end_turn(AgentSession *s, size_t turn_num, const char *model, const char *text, const char *think, int rc, LlmErrorCode code, const char *err);
void bs_harness_apply_usage(AgentSession *s, uint64_t in_tok, uint64_t out_tok, uint64_t cch_tok, double ttft_ms, double tot_ms, bool commit);
int bs_proc_spawn(char *const argv[], char *const envp[], const char *cwd, BsProc *out);
int bs_proc_write_line(BsProc *p, const char *data, size_t len);
int bs_proc_read_line(BsProc *p, int timeout_ms, volatile sig_atomic_t *cancel, Buf *out_line);
void bs_proc_close(BsProc *p, int grace_ms); void bs_proc_format_err(const BsProc *p, const char *pfx, char *out, size_t cap);
static inline bool bs_agent_is_cancelled(const AgentSession *s) { return s && s->tctx.cancel_flag && __atomic_load_n(s->tctx.cancel_flag, __ATOMIC_ACQUIRE); }
static inline bool bs_route_uses_local_slot(const BsConfig *cfg, const char *prov, const char *base) {
    if (base && *base && (is_loopback_url(base) || is_private_peer_url(base))) return true;
    return is_localhost_provider(cfg, prov);
}
const char *bs_agent_resolve_key(AgentSession *s, const char *prov);
void bs_agent_emit_ev(const AgentSession *s, const char *kind, const char *text, const char *tool, const LiveStats *st, bool ok);
void bs_agent_history_push(AgentSession *s, const char *json_msg); void bs_agent_history_push_take(AgentSession *s, Buf *b); void bs_agent_history_clear(AgentSession *s);
static inline void bs_agent_write_user_msg(Buf *b, const char *s, size_t n) { buf_puts(b, "{\"role\":\"user\",\"content\":"); bs_jstr_n(b, s, n); buf_push_c(b, '}'); }
static inline void bs_agent_push_user_msg(AgentSession *s, const char *t, size_t n) { Buf b; buf_init(&b); bs_agent_write_user_msg(&b, t, n); bs_agent_history_push_take(s, &b); }
void bs_agent_append_session_str(AgentSession *s, const char *type, const char *data_json);
int bs_agent_start_inner(AgentSession *s, const BsConfig *cfg, const char *cwd, const char *resume_query, bool continue_latest, bool no_session, int depth, const char *parent_sid, const HiddenPaths *shared_hp, McpClient **shared_mcp_c, size_t n_mcp_c, McpTool *shared_mcp_t, size_t n_mcp_t);
bool bs_agent_tool_allowed(const AgentSession *s, const char *name); void bs_agent_build_tools_array(const AgentSession *s, bool inc_ptc, bool inc_sub, Buf *out);
size_t bs_agent_estimate_history_tokens(const AgentSession *s); size_t bs_agent_compact_trigger_tokens(const AgentSession *s, size_t cw); size_t bs_agent_current_tokens(const AgentSession *s);
void bs_agent_liveness_free(AgentSession *s); void bs_agent_liveness_on_step(AgentSession *s);
bool bs_agent_liveness_record_tool(AgentSession *s, const char *cid, const char *name, const char *args, const char *out, size_t out_len, int rc);
int bs_agent_liveness_on_compact(AgentSession *s); const char *bs_agent_subagent_dov_rules(void);
void bs_agent_evict_turn_blobs(AgentSession *s, const char *prompt, char *user_msg_ptr, size_t n_imgs, char **transient_imgs, size_t n_transient_imgs);
void bs_agent_sanitize_history(AgentSession *s, bool aggressive_trunc); void bs_agent_push_recovery_msg(AgentSession *s, const char *err_summary);
bool bs_agent_sleep_interruptible(int ms, volatile sig_atomic_t *cancel_flag);
bool bs_agent_recover_llm_error(AgentSession *s, LlmErrorCode *final_code, char *final_err, size_t err_cap, int consec_errs, int retry_after_ms, bool *compacted_retry);
char *bs_agent_push_user_turn_msg(AgentSession *s, size_t turn_num, const char *prompt, const ImageAttachment *imgs, size_t n_imgs);
typedef struct { const char *tc_id, *args_json; Buf out; int rc; } SubagentCallReq;
void bs_agent_run_subagent_batch(AgentSession *s, SubagentCallReq *reqs, size_t n);
int bs_agent_run_subagent_one(AgentSession *s, const char *tc_id, const char *args_json, Buf *out);
void bs_agent_subpool_free(AgentSession *s); size_t bs_agent_active_sub_count(const AgentSession *s); bool bs_agent_sub_is_active(const AgentSession *s, const char *id); bool bs_agent_sub_wake_check(void *ctx, const char *id, bool *out_known); bool bs_agent_has_undelivered_subs(const AgentSession *s);
size_t bs_agent_drain_completed_subs(AgentSession *s, size_t turn_num); int bs_agent_wait_any_sub(AgentSession *s); void bs_agent_cancel_all_subs(AgentSession *s);
void bs_agent_append_agents_md(const char *cwd, Buf *out);
int bs_agent_slot_acquire(size_t limit, volatile sig_atomic_t *cancel_flag); void bs_agent_slot_release(int fd); size_t bs_agent_slot_active_count(size_t limit);

/* ---------- Peers, Peerd, Update, Inspect ---------- */
int peerd_run(const char *bind_addr); int peerd_print_cred(uint16_t port);
int peers_cli(int argc, char **argv); void peers_status_summary(const BsConfig *cfg, Buf *out);
int peers_sync(const BsConfig *cfg, const char *peer_name, bool pull, bool push, const char *cwd_only,
               bool all_projects, uint64_t since_days, bool include_tmp, bool dry_run, bool as_json, Buf *out);
void *tunnel_mgr_open(const BsConfig *cfg, const char *provider, char *out_url, size_t ucap, char *out_pin,
                      size_t pcap, char *out_token, size_t tcap, char *out_via, size_t vcap);
void tunnel_mgr_close(void *mgr);
int update_cli(int argc, char **argv, const BsConfig *cfg); void update_check_notice(const BsConfig *cfg, Buf *out_line);
int doctor_cli(const BsConfig *cfg, bool as_json); int inspect_cli(const BsConfig *cfg, const char *cwd, bool as_json);
int tui_run(AgentSession *s, const char *initial_prompt, const ImageAttachment *imgs, size_t n_imgs,
            bool no_alt_screen, bool no_mouse, bool ascii_only);

/* ---------- Markdown & TUI ---------- */
#define MAX_ENTRIES     1024
#define MAX_TOOL_OUTPUT 16384
#define DIALOG_ARM_MS   600
#define ESC_ESC_MS      800
#define CTRLC_QUIT_MS   1500
#define RENDER_BUF_INIT 32768
#define MAX_QUEUE_VIS   4

enum {
    C_BG = 0, C_BG_MAIN, C_BG_HL, C_FG, C_FG_DARK, C_GUTTER, C_COMMENT, C_DARK3, C_DARK5, C_BLUE, C_BLUE1,
    C_CYAN, C_GREEN, C_MAGENTA, C_ORANGE, C_RED, C_TEAL, C_YELLOW, C_PLAN, C_PBORDER, C_PB_ACT, C_DEL_BG, C_INS_BG
};
typedef struct { uint8_t r, g, b; } Rgb;
typedef struct { char *text; size_t len; int fg, bg; bool has_bg, bold, italic, underline, strike; size_t cap; } MdSpan;
typedef struct { MdSpan *spans; size_t n_spans, cap_spans; int line_bg; bool has_line_bg; } MdLine;
typedef struct { MdLine *lines; size_t len, cap; } MdLines;
typedef struct { int fg, bg; bool has_bg, bold, italic, underline, strike; } MdStyle;
typedef struct { char *text; size_t len, cap; MdStyle st; } MdRawSpan;
typedef struct { MdRawSpan *items; size_t len, cap; } MdSpanVec;
typedef struct { const char *outer_first, *outer_cont; int prefix_fg, base_fg, base_bg, width; bool has_base_bg, base_bold; } MdRenderCfg;
typedef enum { MD_ALIGN_LEFT = 0, MD_ALIGN_CENTER, MD_ALIGN_RIGHT } MdColAlign;

void md_lines_free(MdLines *ml); int md_prefix_cols(const MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_pfx);
void md_extract_lines_sel(const MdLines *ml, int l0, int c0, int l1, int c1, Buf *out);
void md_render(const char *text, int width, const char *first_prefix, const char *cont_prefix, int prefix_fg, int base_fg, int base_bg, bool has_base_bg, bool base_bold, MdLines *out);
size_t md_utf8_next(const char *s, size_t len, size_t i); size_t md_utf8_cols(const char *s, size_t len);
char *md_xstrndup(const char *s, size_t len); size_t md_skip_spaces(const char *s, size_t len, size_t pos); size_t md_count_char_run(const char *s, size_t len, size_t pos, char ch);
void md_spanvec_init(MdSpanVec *sv); void md_spanvec_free(MdSpanVec *sv);
void md_spanvec_push(MdSpanVec *sv, const char *s, size_t len, MdStyle st); void md_spanvec_puts(MdSpanVec *sv, const char *s, MdStyle st);
int md_spanvec_cols(const MdSpanVec *sv); void md_line_push_span(MdLine *ln, const char *s, size_t len, MdStyle st);
MdLine *md_lines_add(MdLines *ml, int line_bg, bool has_line_bg);
void md_emit_wrapped(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *inner_first, const MdSpanVec *inner_cont, const MdSpanVec *content, int line_bg, bool has_line_bg);
void md_wrap_cell_to_lines(const MdSpanVec *sv, int col_w, MdLines *cell_lines); void md_table_fit_widths(const int *nat_w, size_t n_cols, int avail, int *col_w);
void md_table_emit_sep(MdLines *out, const MdRenderCfg *cfg, const int *col_w, size_t n_cols, MdStyle sep_st);
void md_table_emit_row(MdLines *out, const MdRenderCfg *cfg, const MdSpanVec *row_cells, const MdColAlign *aligns, const int *col_w, size_t n_cols, MdStyle sep_st, MdStyle pad_st);
size_t md_find_code_span_end(const char *s, size_t len, size_t pos, size_t n, size_t *inner_end_out); void md_parse_inline(const char *s, size_t len, MdStyle st, MdSpanVec *out);

extern const Rgb TUI_PAL[23]; extern const char *const TUI_LOGO[6]; extern const char *const TUI_LOGO_ASCII[5]; extern const char *const TUI_SPIN[10];
typedef struct { const char *name, *desc; bool has_opts; } TuiCmdDef; typedef struct { const char *keys, *act; } TuiKeyDef;
extern const TuiCmdDef TUI_COMMANDS[]; extern const size_t TUI_N_COMMANDS; extern const TuiKeyDef TUI_KEYMAP[]; extern const size_t TUI_N_KEYMAP;

typedef enum { ENT_USER, ENT_ASST, ENT_THOUGHT, ENT_TOOL, ENT_PLAN, ENT_NOTICE, ENT_STATUS, ENT_SUBAGENT } EntryKind;
typedef struct {
    EntryKind kind; Buf text; char name[64], summary[256]; bool open, running, ok, expanded, cached_sel, cached_valid;
    int level, subagent_idx, cached_w, cached_sbg; MdLines cached_md; size_t cached_len;
} Entry;
typedef struct {
    char id[64], task[256], current_action[160]; size_t index, total, tool_count;
    bool running, ok, has_finished, has_result, has_stats; int entry_idx, stream_section; uint64_t started_ms, finished_ms; double decode_tok_s, ttft_ms; Buf log;
} SubagentView;
typedef struct { int entry_idx, start_line, end_line; bool toggleable; } BlockSpan;
typedef struct { char *label, *value, *hint; bool group; } PickItem;
typedef struct { char *left, *right, *value; } DropRow;
typedef enum { DROP_NONE = 0, DROP_CMD, DROP_ARG } DropKind;
typedef enum { MODAL_NONE, MODAL_APPROVAL, MODAL_PICKER, MODAL_TEXT, MODAL_INPUT, MODAL_SUBAGENT } ModalType;
enum { FA_PREV_ENT = 1, FA_TOGGLE_ENT, FA_EXPAND_ALL, FA_PROMPT, FA_MODE, FA_HELP, FA_SUBMIT, FA_CMD, FA_CHAT, FA_DASH, FA_SUBAGENT };
typedef enum { ACT_NONE, ACT_MODE, ACT_MODEL, ACT_MODEL_CUSTOM, ACT_PROVIDER, ACT_RESUME, ACT_DELETE, ACT_LOGOUT,
               ACT_DASH, ACT_SETTINGS, ACT_CYCLE_ALWAYS, ACT_LOGIN, ACT_RENAME, ACT_MAX_AGENTS, ACT_MAX_TOTAL_AGENTS, ACT_REMOTE, ACT_REMOTE_CUSTOM, ACT_HARNESS, ACT_REASONING, ACT_LORA } ModalAct;
typedef struct {
    ModalType type; ModalAct act; char title[128], body[512], hint[160], err[160], act_arg[160];
    char app_tool[64], app_summary[256], app_detail[1024], app_note[128], app_hot_ch;
    bool app_net, app_esc, app_remember, app_typed, app_confirm_always, app_yes_sel, app_from_key, dashboard, secret, searchable, filter_focus;
    int app_sel; uint64_t app_armed_ms, app_hot_exp_ms; PickItem *items; size_t n_items, cap_items, pick_idx, n_tlines, text_off; char **tlines; Buf input;
} Modal;
typedef struct { char *kind, *text, *tool; LiveStats stats; bool has_stats, ok, is_done; int rc; LlmErrorCode code; } UiEv;
typedef struct TuiState TuiState;
typedef struct {
    TuiState *owner; AgentSession *s; UiEv *evq; size_t n_evq, cap_evq;
    volatile sig_atomic_t cancel_flag, bg_flag;
} TuiChatEvq;
typedef struct {
    AgentSession *s; TuiChatEvq *ev; Entry *entries; size_t n_entries, cap_entries;
    SubagentView *subagents; size_t n_subagents, cap_subagents; char **queue; size_t n_queue;
    char title[128]; pthread_t worker; bool worker_active, busy, owns_session;
    uint64_t turn_start_ms; size_t scroll_from_bottom; int64_t send_on_idle, editing_queue_idx;
} TuiBgChat;
struct TuiState {
    AgentSession *s; bool alt_screen, mouse_on, ascii_only, screen_minimal, running, busy, expand_all, expand_thinking, tio_saved, worker_active, app_waiting, app_resolved, drop_wide;
    int cols, rows, focus, sel_entry, ev_pipe[2], desired_col, active_subagent; int64_t send_on_idle;
    int chat_y0, chat_y1, bar_harness_x0, bar_harness_x1, bar_model_x0, bar_model_x1, bar_mode_x0, bar_mode_x1, bar_dash_x0, bar_dash_x1, prompt_y0, prompt_y1, attach_y, attach_clr_x0, attach_clr_x1, drop_y0, drop_y1;
    int queue_y0, queue_y1, queue_send_x0[MAX_QUEUE_VIS], queue_send_x1[MAX_QUEUE_VIS], queue_edit_x0[MAX_QUEUE_VIS], queue_edit_x1[MAX_QUEUE_VIS], queue_cancel_x0[MAX_QUEUE_VIS], queue_cancel_x1[MAX_QUEUE_VIS];
    int welcome_x0, welcome_x1, welcome_y_sc[4], footer_x0[10], footer_x1[10], footer_act[10], modal_x0, modal_y0, modal_x1, modal_y1, modal_list_y0, modal_list_y1;
    int sub_back_x0, sub_back_x1, sub_back_y, sub_prev_x0, sub_prev_x1, sub_next_x0, sub_next_x1, sub_nav_y;
    size_t drop_vis_start, drop_vis_count, queue_vis_idx[MAX_QUEUE_VIS], n_queue_vis, n_footer_hints, modal_vis_start, modal_vis_count;
    int modal_filter_y, hb_end_; uint8_t reasoning_override; size_t n_subagents, cap_subagents, sub_scroll, sub_max_scroll;
    int64_t editing_queue_idx; bool sub_follow; SubagentView *subagents; DropKind drop_kind; struct termios orig_tio;
    volatile sig_atomic_t cancel_local, *cancel_ptr, bg_local, *bg_ptr;
    Entry *entries; size_t n_entries, cap_entries, scroll_from_bottom, total_chat_lines, cursor, prompt_scroll, n_history, n_queue, n_pending_imgs, n_drop, drop_idx, tick, n_spans, cap_spans, n_evq, cap_evq;
    BlockSpan *spans; Buf prompt, hist_draft, stash, out_buf; char **history, **queue; ssize_t hist_idx; ImageAttachment *pending_imgs; DropRow *drop; Modal modal;
    char toast[256], branch[96], cwd_disp[PATH_MAX], drop_title[96], drop_cmd[32], drop_flags[64], app_req_tool[64], app_req_sum[256], app_req_det[1024];
    uint64_t toast_until_ms, last_ctrlc_ms, last_esc_ms, turn_start_ms, last_clip_ms;
    ssize_t psel_anchor; uint8_t drag_kind; bool drag_moved, csel_active, sel_scroll_dirty;
    int drag_x0, drag_y0, csel_l0, csel_c0, csel_l1, csel_c1; size_t chat_vis_start;
    pthread_t worker; pthread_mutex_t mu; pthread_cond_t app_cv; UiEv *evq; ApprovalRequest app_req; ApprovalDecision app_dec;
    TuiChatEvq *active_ev, *app_ev; TuiBgChat **bg_chats; size_t n_bg_chats, cap_bg_chats; bool owns_active_session;
    void *prev_cells, *cur_cells; int prev_cols, prev_rows; size_t cells_cap;
};
enum { K_CHAR = 0x1000, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN, K_DEL, K_BS, K_ENTER, K_NEWLINE, K_TAB, K_STAB, K_ESC,
       K_F1, K_F2, K_F3, K_CTRL_A, K_CTRL_B, K_CTRL_C, K_CTRL_D, K_CTRL_E, K_CTRL_F, K_CTRL_G, K_CTRL_K, K_CTRL_N, K_CTRL_O, K_CTRL_P, K_CTRL_Q, K_CTRL_R,
       K_CTRL_S, K_CTRL_T, K_CTRL_U, K_CTRL_W, K_CTRL_X, K_CTRL_BSLASH, K_CTRL_DOT, K_CTRL_V, K_SUPER_V, K_WORD_LEFT, K_WORD_RIGHT, K_WORD_BS, K_WORD_DEL,
       K_DOC_START, K_DOC_END, K_MW_UP, K_MW_DN, K_M_CLICK, K_M_DRAG, K_M_UP, K_SLEFT, K_SRIGHT, K_SUP, K_SDOWN, K_SHOME, K_SEND, K_CTRL_SHIFT_C, K_PASTE_START };
typedef struct { int code, mx, my; char ch[8]; size_t ch_len; } KeyEv;
typedef struct { size_t start_b, end_b; int ncols; bool is_hard_end; } PromptRow;
typedef struct { PromptRow *rows; size_t n_rows, cap_rows, crow; int ccol; } PromptLayout;
typedef MdLines TuiRLines;

static inline void tui_b_fg(Buf *b, int ci) { const Rgb *c = &TUI_PAL[ci]; buf_printf(b, "\x1b[38;2;%u;%u;%um", c->r, c->g, c->b); }
static inline void tui_b_bg(Buf *b, int ci) { const Rgb *c = &TUI_PAL[ci]; buf_printf(b, "\x1b[48;2;%u;%u;%um", c->r, c->g, c->b); }
static inline void tui_b_rst(Buf *b) { buf_puts(b, "\x1b[0m"); }
static inline void tui_b_mv(Buf *b, int r, int c) { buf_printf(b, "\x1b[%d;%dH", r, c); }

static inline void tui_write_all(int fd, const void *p, size_t n) { (void)bs_write_all_fd(fd, p, n); }
void tui_join_cwd(char *out, size_t cap, const char *cwd, const char *rel);
#define tui_utf8_next md_utf8_next
#define tui_utf8_cols md_utf8_cols
size_t tui_utf8_prev(const char *s, size_t i);
void tui_append_cell_safe(Buf *b, const char *s, size_t len); void tui_fmt_dur(uint64_t ms, char *o, size_t c); void tui_fmt_tok(uint64_t n, char *o, size_t c);
int tui_mode_ci(const char *m); void tui_b_spaces(Buf *b, int n); void tui_b_clip_n(Buf *b, const char *s, size_t len, int mc, int *uc); void tui_b_clip(Buf *b, const char *s, int mc, int *uc);
void tui_sanitize_oneline(const char *s, size_t len, Buf *out, int max_cols); void tui_append_trunc(Buf *dst, const char *s, size_t len);
void tui_b_clip_oneline(Buf *b, const char *s, size_t len, int max_cols);
static inline bool tui_psel_bounds(const TuiState *t, size_t *lo, size_t *hi) {
    if (!t || t->psel_anchor < 0) return false;
    size_t a0 = (size_t)t->psel_anchor, b0 = t->cursor;
    if (a0 > t->prompt.len) a0 = t->prompt.len;
    if (b0 > t->prompt.len) b0 = t->prompt.len;
    if (a0 == b0) return false;
    *lo = a0 < b0 ? a0 : b0; *hi = a0 < b0 ? b0 : a0; return true;
}
void tui_b_line(Buf *b, int r, int c, int fg, bool bd, const char *s, int mc); void tui_b_row_hl(Buf *b, int r, int x, int w, int bg);
void tui_entries_clear(TuiState *t); void tui_format_tool_summary(const char *args_json, char *out, size_t cap);
void tui_reset_hitboxes(TuiState *t); Entry *tui_push_entry(TuiState *t, EntryKind k);
void tui_add_notice(TuiState *t, const char *msg, int lvl); void tui_set_toast(TuiState *t, const char *msg);
void tui_queue_push(TuiState *t, const char *s); void tui_queue_insert(TuiState *t, size_t idx, const char *s); char *tui_queue_take(TuiState *t, size_t idx); void tui_queue_remove(TuiState *t, size_t idx);
void tui_clear_imgs(TuiState *t); void tui_tildify_path(const char *path, char *out, size_t cap); void tui_refresh_git_branch(TuiState *t);
void tui_format_model_label(const BsConfig *cfg, const char *prov, const char *mod, const char *var, char *out, size_t cap);
void tui_count_attach_kinds(const ImageAttachment *imgs, size_t n, size_t *oi, size_t *op);
const char *tui_format_attach_noun(size_t ni, size_t np, bool for_turn, char *out, size_t cap);
void tui_modal_clear(Modal *m); void tui_modal_add_item(Modal *m, const char *lbl, const char *val, const char *hint, bool grp);
void tui_open_text_modal(TuiState *t, const char *title, const char *text); void tui_open_picker(TuiState *t, ModalAct act, const char *title, const char *body, bool dash);
void tui_open_yesno(TuiState *t, ModalAct act, const char *title, const char *body, const char *nl, const char *nv, const char *yl, const char *yv);
void tui_open_input_modal(TuiState *t, ModalAct act, const char *title, const char *body, const char *hint, bool secret, const char *arg);
int tui_load_entry_cb(const char *line, size_t len, void *ctx); bool tui_is_img_ext_n(const char *p, size_t n); bool tui_is_img_ext(const char *p);
void tui_clean_path_token(const char *raw, size_t raw_len, const char *cwd, char *out, size_t cap);
bool tui_try_attach_image_paths(TuiState *t, const char *text, size_t len);
void tui_extract_prompt_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n);
void tui_attach_clipboard_or_text(TuiState *t); void tui_copy_to_clipboard(const char *data, size_t len);
void tui_resolve_app_hotkey(TuiState *t, char hc, uint64_t now); void tui_handle_modal_key(TuiState *t, const KeyEv *k);
#define tui_rlines_free md_lines_free
void tui_rlines_reserve(TuiRLines *rl, size_t need); void tui_rlines_push_plain(TuiRLines *rl, const char *txt, int fg, int bg, bool hb, bool bd, bool it);
bool tui_copy_chat_selection(TuiState *t); void tui_format_model_hint(const BsConfig *cfg, const CatalogModel *m, char *out, size_t cap);
void tui_wrap_plain(TuiRLines *rl, const char *p1, const char *p2, const char *text, int w, int fg, int bg, bool hb, bool bd, bool it);
void tui_build_transcript(TuiState *t, int w, TuiRLines *rl); void tui_drop_clear(TuiState *t);
void tui_drop_push(TuiState *t, const char *left, const char *right, const char *value); void tui_rebuild_dropdown(TuiState *t);
void tui_prompt_layout_free(PromptLayout *pl); int tui_prompt_width(const TuiState *t);
void tui_build_prompt_layout(const char *pin, size_t plen, size_t cursor, int pw, PromptLayout *pl);
size_t tui_prompt_byte_at_row_col(const char *pin, const PromptLayout *pl, size_t target_row, int target_col);
size_t tui_picker_filtered_indices(const Modal *m, size_t *out, size_t cap);
void tui_render_md_line_sel(Buf *b, int row, int x0, int max_cols, const MdLine *rl, int sel_c0, int sel_c1); void tui_render_md_line(Buf *b, int row, int x0, int max_cols, const MdLine *rl);
void tui_handle_footer_click(TuiState *t, int mx); void tui_handle_modal_click(TuiState *t, int mx, int my); void tui_toggle_thinking(TuiState *t);
void tui_draw_box_titled(Buf *b, int x, int y, int w, int h, int bd, int bg, const char *title, int tfg); void tui_render_ui(TuiState *t); void tui_flush_frame(TuiState *t);
void tui_subagents_clear(TuiState *t); bool tui_subagent_handle_event(TuiState *t, const UiEv *ev); void tui_subagent_finish_active(TuiState *t);
void tui_subagent_record_loaded(TuiState *t, const char *id, const char *name, const char *args_s);
bool tui_subagent_apply_loaded_result(TuiState *t, const char *tool_call_id, const char *text, bool is_err);
void tui_subagent_open_modal(TuiState *t, int idx); void tui_subagent_open_latest(TuiState *t); void tui_subagent_switch(TuiState *t, int delta);
void tui_render_subagent_card(const TuiState *t, const Entry *e, int w, int sbg, bool sel, TuiRLines *rl);
void tui_render_subagent_modal(TuiState *t, Buf *b); bool tui_subagent_handle_click(TuiState *t, int mx, int my); void tui_subagent_handle_key(TuiState *t, const KeyEv *k);
const char *tui_canonical_cmd(const char *raw); bool tui_cmd_has_opts(const char *name); bool tui_strip_flag(char *arg, const char *flag);
bool tui_tokens_match(const char *h1, const char *h2, const char *h3, const char *query);
void tui_resolve_subagent_target(const AgentSession *s, char *op, size_t pc, char *om, size_t mc);
void tui_set_cfg(TuiState *t, const char *k, const char *v, bool su, bool sp, const char *okm);
void tui_toggle_dashboard(TuiState *t); void tui_open_keyhelp(TuiState *t, bool with_cmds);
void tui_exec_picker_selection(TuiState *t, ModalAct act, const char *act_arg, char *val);
void tui_reset_fresh_session(TuiState *t, const char *notice); void tui_resume_session_id(TuiState *t, const char *sid);
void tui_chat_first_prompt(const Entry *entries, size_t n_entries, char *out, size_t cap);
bool tui_park_and_new_session(TuiState *t, const char *notice); void tui_park_and_resume_session(TuiState *t, const char *sid);
bool tui_switch_bg_chat(TuiState *t, size_t idx); void tui_bg_chats_shutdown(TuiState *t); size_t tui_bg_busy_count(const TuiState *t);
void tui_bind_active_ev(TuiState *t); bool tui_start_new_chat_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs);
void tui_exec_slash_command(TuiState *t, const char *raw_line);
void tui_cycle_mode(TuiState *t); void tui_queue_start_idx(TuiState *t, size_t idx);
void tui_begin_edit_queued(TuiState *t, size_t idx); void tui_cancel_queued(TuiState *t, size_t idx); void tui_send_queued_now(TuiState *t, size_t idx); void tui_queue_persist(TuiState *t);
void tui_prompt_ins(Buf *p, size_t *cur, const char *s, size_t n); void tui_prompt_del(Buf *p, size_t from, size_t to, size_t *cur);
size_t tui_word_left_pos(const char *s, size_t cur); void tui_submit_prompt(TuiState *t);
void tui_handle_paste(TuiState *t, const char *data, size_t len); bool tui_parse_next_key(const unsigned char *buf, size_t *pos, size_t len, KeyEv *ev);
void tui_handle_key(TuiState *t, const KeyEv *k); bool tui_start_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs); void tui_cancel_turn(TuiState *t); void tui_drain_worker_events(TuiState *t, bool *out_urgent, bool *out_stream);
void tui_apply_approval(TuiState *t, ApprovalDecision dec);
int tui_render_harness_pill(TuiState *t, Buf *b, int *used, int max_x); void tui_open_harness_picker(TuiState *t, bool session_only);
void tui_exec_harness_cmd(TuiState *t, char *arg); void tui_exec_harness_picker(TuiState *t, const char *act_arg, const char *val);
ReasoningMode tui_effective_reasoning(const TuiState *t); int tui_reasoning_drawer_height(const TuiState *t, int rem);
void tui_render_reasoning_drawer(TuiState *t, Buf *b, int y, int h); void tui_append_reasoning_status(const TuiState *t, char *ptitle, size_t cap);
void tui_exec_reasoning_cmd(TuiState *t, char *arg); void tui_exec_reasoning_picker(TuiState *t, const char *act_arg, const char *val);
void tui_exec_lora_cmd(TuiState *t, char *arg); void tui_exec_lora_picker(TuiState *t, const char *act_arg, const char *val);

static inline void tui_host_names(const BsConfig *cfg, char exec_h[128], char client_h[128]) {
    exec_h[0] = client_h[0] = '\0';
    char hn[128] = {0};
    if (gethostname(hn, sizeof(hn) - 1) == 0 && hn[0]) {
        char *d = strchr(hn, '.'); if (d) *d = '\0';
        snprintf(exec_h, 128, "%s", (!strcmp(BS_OS_NAME, "macos") && !config_find_peer(cfg, "mac")) ? "mac" : hn);
    }
    const char *ch = getenv("BS_CLIENT_HOST");
    snprintf(client_h, 128, "%s", (ch && ch[0]) ? ch : exec_h);
}
static inline bool tui_sync_client_remote(const BsConfig *cfg, const char *val) {
    const char *ra = getenv("BS_REMOTE_ACTIVE");
    if (!ra || !ra[0]) return false;
    char eh[128], ch[128]; tui_host_names(cfg, eh, ch);
    if (!ch[0] || !strcasecmp(ch, eh)) return false;
    const PeerConfig *p = config_find_peer(cfg, ch);
    const char *tgt = (p && p->ssh && p->ssh[0]) ? p->ssh : ch;
    const char *nv = (val && val[0]) ? val : "off";
    if (!peers_valid_ssh_host(tgt) || (strcmp(nv, "off") != 0 && !peers_valid_ssh_host(nv))) return false;
    char cmd[512];
    snprintf(cmd, sizeof(cmd), "export PATH=\"$HOME/.local/bin:/opt/homebrew/bin:/usr/local/bin:$PATH\"; bscode config set remote_host %s", nv);
    char *av[] = { "ssh", "-q", "-o", "BatchMode=yes", "-o", "ConnectTimeout=3", "--", (char *)tgt, cmd, NULL };
    Buf ob, eb; buf_init(&ob); buf_init(&eb);
    int rc = peers_run_proc_io(av, NULL, 0, 4000, &ob, &eb);
    buf_free(&ob); buf_free(&eb);
    return rc == 0;
}
typedef struct { int st; size_t pfx; Buf raw; } Osc52Filter;
bool tui_copy_local_clipboard(const char *data, size_t len);
void bs_osc52_filter_feed(Osc52Filter *f, const uint8_t *in, size_t n, Buf *out, bool (*on_clip)(const char *d, size_t l, void *ctx), void *ctx);
int bs_remote_ssh_pty(char *const argv[]);

#endif
