#ifndef BS_TUI_INTERNAL_H
#define BS_TUI_INTERNAL_H

#include "../bs.h"
#include "markdown.h"
#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif
#include <termios.h>

#define MAX_ENTRIES 1024
#define MAX_TOOL_OUTPUT 16384
#define DIALOG_ARM_MS 600
#define ESC_ESC_MS 800
#define CTRLC_QUIT_MS 1500
#define RENDER_BUF_INIT 32768
#define MAX_QUEUE_VIS 4

typedef struct { uint8_t r, g, b; } Rgb;

enum {
    C_BG = 0, C_BG_MAIN, C_BG_HL, C_FG, C_FG_DARK, C_GUTTER, C_COMMENT,
    C_DARK3, C_DARK5, C_BLUE, C_BLUE1, C_CYAN, C_GREEN, C_MAGENTA,
    C_ORANGE, C_RED, C_TEAL, C_YELLOW, C_PLAN, C_PBORDER, C_PB_ACT,
    C_DEL_BG, C_INS_BG
};

extern const Rgb TUI_PAL[23];
extern const char *const TUI_LOGO[6];
extern const char *const TUI_LOGO_ASCII[5];
extern const char *const TUI_SPIN[10];

typedef struct { const char *name, *desc; bool has_opts; } TuiCmdDef;
typedef struct { const char *keys, *act; } TuiKeyDef;
extern const TuiCmdDef TUI_COMMANDS[];
extern const size_t TUI_N_COMMANDS;
extern const TuiKeyDef TUI_KEYMAP[];
extern const size_t TUI_N_KEYMAP;

typedef enum { ENT_USER, ENT_ASST, ENT_THOUGHT, ENT_TOOL, ENT_PLAN, ENT_NOTICE, ENT_STATUS, ENT_SUBAGENT } EntryKind;
typedef struct { EntryKind kind; Buf text; char name[64], summary[256]; bool open, running, ok, expanded; int level, subagent_idx; } Entry;
typedef struct {
    char id[64];
    size_t index, total, tool_count;
    char task[256];
    char current_action[160];
    bool running, ok, has_finished, has_result;
    int stream_section;
    uint64_t started_ms, finished_ms;
    Buf log;
} SubagentView;
typedef struct { int entry_idx, start_line, end_line; bool toggleable; } BlockSpan;
typedef struct { char *label, *value, *hint; bool group; } PickItem;
typedef struct { char *left, *right, *value; } DropRow;
typedef enum { DROP_NONE = 0, DROP_CMD, DROP_ARG } DropKind;
typedef enum { MODAL_NONE, MODAL_APPROVAL, MODAL_PICKER, MODAL_TEXT, MODAL_INPUT, MODAL_SUBAGENT } ModalType;
enum {
    FA_PREV_ENT = 1, FA_TOGGLE_ENT, FA_EXPAND_ALL, FA_PROMPT, FA_MODE,
    FA_HELP, FA_SUBMIT, FA_CMD, FA_CHAT, FA_DASH, FA_SUBAGENT
};
typedef enum {
    ACT_NONE, ACT_MODE, ACT_MODEL, ACT_MODEL_CUSTOM, ACT_PROVIDER, ACT_RESUME,
    ACT_DELETE, ACT_LOGOUT, ACT_DASH, ACT_SETTINGS, ACT_CYCLE_ALWAYS,
    ACT_LOGIN, ACT_RENAME, ACT_MAX_AGENTS
} ModalAct;

typedef struct {
    ModalType type; ModalAct act;
    char title[128], body[512], hint[160], err[160], act_arg[160];
    char app_tool[64], app_summary[256], app_detail[1024], app_note[128], app_hot_ch;
    bool app_net, app_esc, app_remember, app_typed, app_confirm_always, app_yes_sel, app_from_key;
    bool dashboard, secret, searchable;
    int app_sel;
    uint64_t app_armed_ms, app_hot_exp_ms;
    PickItem *items; size_t n_items, cap_items, pick_idx, n_tlines, text_off;
    char **tlines; Buf input;
} Modal;

typedef struct {
    char *kind, *text, *tool;
    LiveStats stats;
    bool has_stats, ok, is_done;
    int rc;
    LlmErrorCode code;
} UiEv;

typedef struct {
    AgentSession *s;
    bool alt_screen, mouse_on, ascii_only, screen_minimal, running, busy;
    bool expand_all, expand_thinking, tio_saved, worker_active, app_waiting, app_resolved, drop_wide;
    int cols, rows, focus, sel_entry, chat_y0, chat_y1, ev_pipe[2], desired_col;
    int bar_model_x0, bar_model_x1, bar_mode_x0, bar_mode_x1, bar_dash_x0, bar_dash_x1;
    int prompt_y0, prompt_y1, attach_y, attach_clr_x0, attach_clr_x1;
    int drop_y0, drop_y1; size_t drop_vis_start, drop_vis_count;
    int queue_y0, queue_y1;
    int queue_edit_x0[MAX_QUEUE_VIS], queue_edit_x1[MAX_QUEUE_VIS];
    int queue_cancel_x0[MAX_QUEUE_VIS], queue_cancel_x1[MAX_QUEUE_VIS];
    size_t queue_vis_idx[MAX_QUEUE_VIS], n_queue_vis;
    int64_t editing_queue_idx;
    int welcome_x0, welcome_x1, welcome_y_sc[4];
    int footer_x0[10], footer_x1[10], footer_act[10]; size_t n_footer_hints;
    int modal_x0, modal_y0, modal_x1, modal_y1, modal_list_y0, modal_list_y1;
    size_t modal_vis_start, modal_vis_count;
    SubagentView *subagents; size_t n_subagents, cap_subagents;
    int active_subagent; size_t sub_scroll, sub_max_scroll; bool sub_follow;
    int sub_back_x0, sub_back_x1, sub_back_y;
    int sub_prev_x0, sub_prev_x1, sub_next_x0, sub_next_x1, sub_nav_y;
    DropKind drop_kind;
    struct termios orig_tio;
    volatile sig_atomic_t cancel_local, *cancel_ptr, bg_local, *bg_ptr;
    Entry *entries; size_t n_entries, cap_entries, scroll_from_bottom, total_chat_lines, cursor, prompt_scroll;
    size_t n_history, n_queue, n_pending_imgs, n_drop, drop_idx, tick, n_spans, cap_spans, n_evq, cap_evq;
    BlockSpan *spans; Buf prompt, hist_draft, stash, out_buf;
    char **history, **queue; ssize_t hist_idx;
    ImageAttachment *pending_imgs; DropRow *drop; Modal modal;
    char toast[256], branch[96], cwd_disp[PATH_MAX], drop_title[96], drop_cmd[32], drop_flags[64];
    char app_req_tool[64], app_req_sum[256], app_req_det[1024];
    uint64_t toast_until_ms, last_ctrlc_ms, last_esc_ms, turn_start_ms, last_clip_ms;
    pthread_t worker; pthread_mutex_t mu; pthread_cond_t app_cv;
    UiEv *evq; ApprovalRequest app_req; ApprovalDecision app_dec;
} TuiState;

enum {
    K_CHAR = 0x1000, K_UP, K_DOWN, K_LEFT, K_RIGHT, K_HOME, K_END, K_PGUP, K_PGDN,
    K_DEL, K_BS, K_ENTER, K_NEWLINE, K_TAB, K_STAB, K_ESC,
    K_F1, K_F2, K_F3, K_CTRL_A, K_CTRL_B, K_CTRL_C, K_CTRL_D, K_CTRL_E, K_CTRL_F, K_CTRL_G,
    K_CTRL_K, K_CTRL_N, K_CTRL_O, K_CTRL_P, K_CTRL_Q, K_CTRL_R, K_CTRL_S, K_CTRL_T,
    K_CTRL_U, K_CTRL_W, K_CTRL_X, K_CTRL_BSLASH, K_CTRL_DOT, K_CTRL_V, K_SUPER_V,
    K_WORD_LEFT, K_WORD_RIGHT, K_WORD_BS, K_WORD_DEL, K_DOC_START, K_DOC_END,
    K_MW_UP, K_MW_DN, K_M_CLICK, K_PASTE_START
};

typedef struct { int code, mx, my; char ch[8]; size_t ch_len; } KeyEv;
typedef struct { size_t start_b, end_b; int ncols; bool is_hard_end; } PromptRow;
typedef struct { PromptRow *rows; size_t n_rows, cap_rows; size_t crow; int ccol; } PromptLayout;

/* tui_state.c */
void tui_write_all(int fd, const void *p, size_t n);
void tui_join_cwd(char *out, size_t cap, const char *cwd, const char *rel);
size_t tui_utf8_next(const char *s, size_t len, size_t i);
size_t tui_utf8_prev(const char *s, size_t i);
size_t tui_utf8_cols(const char *s, size_t len);
void tui_append_cell_safe(Buf *b, const char *s, size_t len);
void tui_fmt_dur(uint64_t ms, char *o, size_t c);
void tui_fmt_tok(uint64_t n, char *o, size_t c);
int tui_mode_ci(const char *m);
void tui_b_fg(Buf *b, int ci);
void tui_b_bg(Buf *b, int ci);
void tui_b_rst(Buf *b);
void tui_b_mv(Buf *b, int r, int c);
void tui_b_spaces(Buf *b, int n);
void tui_b_clip(Buf *b, const char *s, int mc, int *uc);
void tui_b_line(Buf *b, int r, int c, int fg, bool bd, const char *s, int mc);
void tui_b_row_hl(Buf *b, int r, int x, int w, int bg);
void tui_entries_clear(TuiState *t);
void tui_format_tool_summary(const char *args_json, char *out, size_t cap);
void tui_reset_hitboxes(TuiState *t);
Entry *tui_push_entry(TuiState *t, EntryKind k);
void tui_add_notice(TuiState *t, const char *msg, int lvl);
void tui_set_toast(TuiState *t, const char *msg);
void tui_queue_push(TuiState *t, const char *s);
void tui_queue_insert(TuiState *t, size_t idx, const char *s);
void tui_queue_remove(TuiState *t, size_t idx);
void tui_clear_imgs(TuiState *t);
void tui_tildify_path(const char *path, char *out, size_t cap);
void tui_refresh_git_branch(TuiState *t);
void tui_format_model_label(const BsConfig *cfg, const char *prov, const char *mod, const char *var, char *out, size_t cap);
void tui_count_attach_kinds(const ImageAttachment *imgs, size_t n, size_t *oi, size_t *op);
const char *tui_format_attach_noun(size_t ni, size_t np, bool for_turn, char *out, size_t cap);
void tui_modal_clear(Modal *m);
void tui_modal_add_item(Modal *m, const char *lbl, const char *val, const char *hint, bool grp);
void tui_open_text_modal(TuiState *t, const char *title, const char *text);
void tui_open_picker(TuiState *t, ModalAct act, const char *title, const char *body, bool dash);
void tui_open_yesno(TuiState *t, ModalAct act, const char *title, const char *body, const char *nl, const char *nv, const char *yl, const char *yv);
void tui_open_input_modal(TuiState *t, ModalAct act, const char *title, const char *body, const char *hint, bool secret, const char *arg);
int tui_load_entry_cb(const char *line, size_t len, void *ctx);

/* tui_clipboard.c */
bool tui_is_img_ext_n(const char *p, size_t n);
bool tui_is_img_ext(const char *p);
void tui_clean_path_token(const char *raw, size_t raw_len, const char *cwd, char *out, size_t cap);
bool tui_try_attach_image_paths(TuiState *t, const char *text, size_t len);
void tui_extract_prompt_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n);
void tui_attach_clipboard_or_text(TuiState *t);

/* tui_transcript.c */
typedef struct { MdLine *lines; size_t len, cap; } TuiRLines;
void tui_rlines_free(TuiRLines *rl);
void tui_rlines_push_plain(TuiRLines *rl, const char *txt, int fg, int bg, bool hb, bool bd, bool it);
void tui_wrap_plain(TuiRLines *rl, const char *p1, const char *p2, const char *text, int w, int fg, int bg, bool hb, bool bd, bool it);
void tui_build_transcript(TuiState *t, int w, TuiRLines *rl);
void tui_drop_clear(TuiState *t);
void tui_drop_push(TuiState *t, const char *left, const char *right, const char *value);
void tui_rebuild_dropdown(TuiState *t);
void tui_prompt_layout_free(PromptLayout *pl);
int tui_prompt_width(const TuiState *t);
void tui_build_prompt_layout(const char *pin, size_t plen, size_t cursor, int pw, PromptLayout *pl);
size_t tui_prompt_byte_at_row_col(const char *pin, const PromptLayout *pl, size_t target_row, int target_col);

/* tui_render.c */
size_t tui_picker_filtered_indices(const Modal *m, size_t *out, size_t cap);
void tui_render_md_line(Buf *b, int row, int x0, int max_cols, const MdLine *rl);
void tui_draw_box_titled(Buf *b, int x, int y, int w, int h, int bd, int bg, const char *title, int tfg);
void tui_render_ui(TuiState *t);

/* tui_subagent.c */
void tui_subagents_clear(TuiState *t);
bool tui_subagent_handle_event(TuiState *t, const UiEv *ev);
void tui_subagent_finish_active(TuiState *t);
void tui_subagent_record_loaded(TuiState *t, const char *id, const char *name, const char *args_s);
bool tui_subagent_apply_loaded_result(TuiState *t, const char *tool_call_id, const char *text, bool is_err);
void tui_subagent_open_modal(TuiState *t, int idx);
void tui_subagent_open_latest(TuiState *t);
void tui_subagent_switch(TuiState *t, int delta);
void tui_render_subagent_card(const TuiState *t, const Entry *e, int w, int sbg, bool sel, TuiRLines *rl);
void tui_render_subagent_modal(TuiState *t, Buf *b);
bool tui_subagent_handle_click(TuiState *t, int mx, int my);
void tui_subagent_handle_key(TuiState *t, const KeyEv *k);

/* tui_commands.c */
const char *tui_canonical_cmd(const char *raw);
bool tui_cmd_has_opts(const char *name);
bool tui_strip_flag(char *arg, const char *flag);
bool tui_tokens_match(const char *h1, const char *h2, const char *h3, const char *query);
void tui_resolve_subagent_target(const AgentSession *s, char *op, size_t pc, char *om, size_t mc);
void tui_set_cfg(TuiState *t, const char *k, const char *v, bool su, bool sp, const char *okm);
void tui_toggle_dashboard(TuiState *t);
void tui_open_keyhelp(TuiState *t, bool with_cmds);
void tui_reset_fresh_session(TuiState *t, const char *notice);
void tui_resume_session_id(TuiState *t, const char *sid);
void tui_exec_slash_command(TuiState *t, const char *raw_line);
void tui_begin_edit_queued(TuiState *t, size_t idx);
void tui_cancel_queued(TuiState *t, size_t idx);
void tui_queue_persist(TuiState *t);

/* tui_input.c */
void tui_prompt_ins(Buf *p, size_t *cur, const char *s, size_t n);
void tui_prompt_del(Buf *p, size_t from, size_t to, size_t *cur);
size_t tui_word_left_pos(const char *s, size_t cur);
void tui_submit_prompt(TuiState *t);
void tui_handle_paste(TuiState *t, const char *data, size_t len);
void tui_resolve_app_hotkey(TuiState *t, char hc, uint64_t now);
bool tui_parse_next_key(const unsigned char *buf, size_t *pos, size_t len, KeyEv *ev);
void tui_handle_key(TuiState *t, const KeyEv *k);

/* tui_main.c */
void tui_start_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs);
void tui_apply_approval(TuiState *t, ApprovalDecision dec);

#endif
