#ifndef BS_AGENT_INT_H
#define BS_AGENT_INT_H

#include "bs.h"

void bs_agent_jstr_q(Buf *b, const char *s, size_t n);
void bs_agent_emit_ev(const AgentSession *s, const char *kind, const char *text,
                      const char *tool, const LiveStats *st, bool ok);
void bs_agent_history_push(AgentSession *s, const char *json_msg);
void bs_agent_history_clear(AgentSession *s);
void bs_agent_append_session_str(AgentSession *s, const char *type, const char *data_json);
int bs_agent_start_inner(AgentSession *s, const BsConfig *cfg, const char *cwd,
                         const char *resume_query, bool continue_latest, bool no_session,
                         int depth, const char *parent_sid, const HiddenPaths *shared_hp,
                         McpClient **shared_mcp_c, size_t n_mcp_c,
                         McpTool *shared_mcp_t, size_t n_mcp_t);
bool bs_agent_tool_allowed(const AgentSession *s, const char *name);
void bs_agent_build_tools_array(const AgentSession *s, bool inc_ptc, bool inc_sub, Buf *out);
size_t bs_agent_estimate_history_tokens(const AgentSession *s);
void bs_agent_evict_turn_blobs(AgentSession *s, const char *prompt, char *user_msg_ptr,
                               size_t n_imgs, char **transient_imgs, size_t n_transient_imgs);
void bs_agent_sanitize_history(AgentSession *s, bool aggressive_trunc);
void bs_agent_push_recovery_msg(AgentSession *s, const char *err_summary);
bool bs_agent_sleep_interruptible(int ms, volatile sig_atomic_t *cancel_flag);
bool bs_agent_recover_llm_error(AgentSession *s, LlmErrorCode *final_code, char *final_err,
                                size_t err_cap, int consec_errs, bool *compacted_retry);
char *bs_agent_push_user_turn_msg(AgentSession *s, size_t turn_num, const char *prompt,
                                  const ImageAttachment *imgs, size_t n_imgs);

typedef struct {
    const char *tc_id;
    const char *args_json;
    Buf out;
    int rc;
} SubagentCallReq;

void bs_agent_run_subagent_batch(AgentSession *s, SubagentCallReq *reqs, size_t n);
int bs_agent_run_subagent_one(AgentSession *s, const char *tc_id, const char *args_json, Buf *out);

#endif
