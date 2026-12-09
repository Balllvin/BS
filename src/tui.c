#include "bs.h"
#include <termios.h>

#define MAX_ENTRIES 1024
#define MAX_TOOL_OUTPUT 16384
#define DIALOG_ARM_MS 600
#define ESC_ESC_MS 800
#define CTRLC_QUIT_MS 1500
#define RENDER_BUF_INIT 32768

typedef struct { uint8_t r, g, b; } Rgb;
enum { C_BG, C_BG_MAIN, C_BG_HL, C_FG, C_FG_DARK, C_GUTTER, C_COMMENT, C_DARK3, C_DARK5, C_BLUE, C_BLUE1, C_CYAN, C_GREEN, C_MAGENTA, C_ORANGE, C_RED, C_TEAL, C_YELLOW, C_PLAN, C_PBORDER, C_PB_ACT, C_DEL_BG, C_INS_BG };
static const Rgb PAL[] = {
    {10,10,10},{20,20,20},{36,36,36},{225,225,225},{200,200,200},{65,65,65},{108,108,108},{90,90,90},{120,120,120},
    {122,162,247},{58,149,171},{125,207,255},{158,206,106},{187,154,247},{255,158,100},{247,118,142},{26,188,156},
    {224,175,104},{255,219,141},{50,50,55},{80,80,88},{66,14,20},{6,56,6}
};
static const char *const LOGO[] = {
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97 \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x9d\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97\xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x91",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x9d\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x91",
    "\xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d \xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d",
};
static const char *const LOGO_ASCII[] = { " ____   ____ ", "| __ ) / ___|", "|  _ \\ \\___ \\", "| |_) | ___) |", "|____/ |____/ " };
static const char *const SPIN[] = { "\xe2\xa0\x8b","\xe2\xa0\x99","\xe2\xa0\xb9","\xe2\xa0\xb8","\xe2\xa0\xbc","\xe2\xa0\xb4","\xe2\xa0\xa6","\xe2\xa0\xa7","\xe2\xa0\x87","\xe2\xa0\x8f" };
static const struct { const char *name, *desc; bool has_opts; } COMMANDS[] = {
    {"/help","commands & keys",false},{"/changelog","version changelog",false},{"/plan","plan mode; /plan <task>",false},{"/ask","ask mode (y/a/n)",false},{"/auto","toggle auto mode",false},{"/dont-ask","decline approvals",false},
    {"/always-approve","toggle always-approve",false},{"/model","choose model (--session)",true},{"/provider","switch provider",true},{"/mode","pick/set mode",true},{"/effort","reasoning effort (--session)",true},{"/variant","nitro|floor|exacto|off",true},
    {"/fallback","fallback models",true},{"/subagents","subagent model",true},{"/subagent-effort","subagent effort",true},{"/max-agents","max agents: <n>|off",true},{"/resume","resume session",false},{"/new","new session",false},
    {"/compact","summarize context",false},{"/context","context & sandbox",false},{"/copy","copy answer: [N] [file]",false},{"/export","export markdown",false},{"/history","prompt history",false},{"/recap","session recap",false},
    {"/rename","rename session",false},{"/delete","delete session",false},{"/session-info","session details",false},{"/usage","token usage",false},{"/view-plan","show plan",false},{"/settings","view settings",false},
    {"/login","set API key",false},{"/logout","remove API key",false},{"/mcps","MCP servers",false},{"/peers","remote peers",false},{"/sync","sync peer sessions",true},{"/doctor","health checks",false},
    {"/release-notes","changelog",false},{"/image","attach image",true},{"/skills","loaded skills",false},{"/transcript","full transcript",false},{"/find","search chat",false},{"/queue","queued prompts",false},
    {"/privacy","privacy info",false},{"/docs","bundled docs",true},{"/tutorial","quick tips",false},{"/shortcuts","keys & mouse",false},{"/dashboard","session dashboard",false},{"/fullscreen","fullscreen list",false},
    {"/minimal","short list",false},{"/rewind","fresh chat, keep log",false},{"/mouse","toggle mouse",true},{"/quit","exit",false},
};
static const struct { const char *keys, *act; } KEYMAP[] = {
    {"Enter","send/queue prompt"},{"Ctrl+O/E","fold/unfold blocks"},{"Tab","focus or complete"},{"Ctrl+C","clear/stop/quit(2x)"},{"Ctrl+X","stop turn/shortcuts"},
    {"Esc","close; 2x stash"},{"Shift+Tab","cycle mode"},{"Ctrl+P","command palette"},{"Ctrl+./F1","shortcuts"},{"F2","settings"},{"Ctrl+D/Q","quit"},
    {"Ctrl+\\","dashboard"},{"Up/Down/k/j","select/history"},{"Left/Right/h/l","collapse/expand"},{"PgUp/PgDn","scroll page"},{"Ctrl+S","stash/restore"},
    {"Ctrl+A/E/U/K/W","line/word edit"},{"Ctrl+T/N/R","plan/new/resume"},{"!","shell (!cmd)"},{"Mouse","scroll/toggle block"},
};

typedef enum { ENT_USER, ENT_ASST, ENT_THOUGHT, ENT_TOOL, ENT_PLAN, ENT_NOTICE, ENT_STATUS } EntryKind;
typedef struct { EntryKind kind; Buf text; char name[64], summary[256]; bool open, running, ok, expanded; int level; } Entry;
typedef struct { int entry_idx, start_line, end_line; bool toggleable; } BlockSpan;
typedef struct { char *label, *value, *hint; bool group; } PickItem;
typedef struct { char *left, *right, *value; } DropRow;
typedef enum { DROP_NONE = 0, DROP_CMD, DROP_ARG } DropKind;
typedef enum { MODAL_NONE, MODAL_APPROVAL, MODAL_PICKER, MODAL_TEXT, MODAL_INPUT } ModalType;
typedef enum { ACT_NONE, ACT_MODE, ACT_MODEL, ACT_MODEL_CUSTOM, ACT_PROVIDER, ACT_RESUME, ACT_DELETE, ACT_LOGOUT, ACT_DASH, ACT_SETTINGS, ACT_CYCLE_ALWAYS, ACT_LOGIN, ACT_RENAME, ACT_MAX_AGENTS } ModalAct;
typedef struct {
    ModalType type; ModalAct act; char title[128], body[512], hint[160], err[160], act_arg[160], app_tool[64], app_summary[256], app_detail[1024], app_note[128], app_hot_ch;
    bool app_net, app_esc, app_remember, app_typed, app_confirm_always, app_yes_sel, app_from_key, dashboard, secret, searchable; int app_sel; uint64_t app_armed_ms, app_hot_exp_ms;
    PickItem *items; size_t n_items, cap_items, pick_idx, n_tlines, text_off; char **tlines; Buf input;
} Modal;
typedef struct { char *kind, *text, *tool; LiveStats stats; bool has_stats, ok, is_done; int rc; LlmErrorCode code; } UiEv;
typedef struct {
    AgentSession *s; bool alt_screen, mouse_on, ascii_only, screen_minimal, running, busy, expand_all, tio_saved, worker_active, app_waiting, app_resolved, drop_wide;
    int cols, rows, focus, sel_entry, chat_y0, chat_y1, ev_pipe[2]; DropKind drop_kind; struct termios orig_tio; volatile sig_atomic_t cancel_local, *cancel_ptr;
    Entry *entries; size_t n_entries, cap_entries, scroll_from_bottom, total_chat_lines, cursor, n_history, n_queue, n_pending_imgs, n_drop, drop_idx, tick, n_spans, cap_spans, n_evq, cap_evq;
    BlockSpan *spans; Buf prompt, hist_draft, stash, out_buf; char **history, **queue; ssize_t hist_idx; ImageAttachment *pending_imgs; DropRow *drop; Modal modal;
    char toast[256], branch[96], cwd_disp[PATH_MAX], drop_title[96], drop_cmd[32], drop_flags[64], app_req_tool[64], app_req_sum[256], app_req_det[1024]; uint64_t toast_until_ms, last_ctrlc_ms, last_esc_ms, turn_start_ms;
    pthread_t worker; pthread_mutex_t mu; pthread_cond_t app_cv; UiEv *evq; ApprovalRequest app_req; ApprovalDecision app_dec;
} TuiState;

static int g_win_pipe[2] = {-1, -1};
static volatile sig_atomic_t g_sig_quit = 0;
static void on_winch(int s) { (void)s; if (g_win_pipe[1] >= 0) { char b = 'W'; ssize_t r = write(g_win_pipe[1], &b, 1); (void)r; } }
static void on_term_sig(int s) { (void)s; g_sig_quit = 1; }
static void set_nb(int fd) { int fl = fcntl(fd, F_GETFL, 0); if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK); }
static void write_all(int fd, const void *p, size_t n) {
    const char *c = (const char *)p;
    for (size_t off = 0; off < n; ) { ssize_t w = write(fd, c + off, n - off); if (w < 0) { if (errno == EINTR || errno == EAGAIN) continue; break; } off += (size_t)w; }
}
static void join_cwd_path(char *out, size_t cap, const char *cwd, const char *rel) {
    if (!rel) rel = "";
    if (rel[0] == '/') { snprintf(out, cap, "%s", rel); return; }
    size_t cl = cwd ? strlen(cwd) : 0;
    if (cl + 2 >= cap) { snprintf(out, cap, "%.*s", (int)(cap - 1), cwd ? cwd : ""); return; }
    memcpy(out, cwd, cl); out[cl] = '/'; snprintf(out + cl + 1, cap - cl - 1, "%s", rel);
}
static size_t utf8_next_b(const char *s, size_t len, size_t i) {
    if (i >= len) return len;
    unsigned char c = (unsigned char)s[i];
    size_t a = (c < 0x80) ? 1 : ((c & 0xE0) == 0xC0) ? 2 : ((c & 0xF0) == 0xE0) ? 3 : ((c & 0xF8) == 0xF0) ? 4 : 1;
    if (i + a > len) return len;
    for (size_t k = 1; k < a; k++) if (((unsigned char)s[i + k] & 0xC0) != 0x80) return i + 1;
    return i + a;
}
static size_t utf8_prev_b(const char *s, size_t i) { size_t j = i ? i - 1 : 0; while (j > 0 && ((unsigned char)s[j] & 0xC0) == 0x80) j--; return j; }
static size_t utf8_cols(const char *s, size_t len) { size_t c = 0; for (size_t i = 0; i < len; i = utf8_next_b(s, len, i)) c++; return c; }
static void append_cell_safe(Buf *b, const char *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\x1b') {
            i++;
            if (i < len && s[i] == '[') { for (i++; i < len && !((unsigned char)s[i] >= '@' && (unsigned char)s[i] <= '~'); i++) {} if (i < len) i++; }
            else if (i < len && s[i] == ']') { for (i++; i < len; i++) { if (s[i] == '\x07') { i++; break; } if (s[i] == '\x1b' && i + 1 < len && s[i + 1] == '\\') { i += 2; break; } } }
        } else if (c == '\t') { buf_puts(b, "  "); i++; }
        else if (c < 0x20 && c != '\n') i++;
        else { size_t nx = utf8_next_b(s, len, i); buf_push(b, s + i, nx - i); i = nx; }
    }
}
static void fmt_dur(uint64_t ms, char *o, size_t c) { double s = (double)ms / 1000.0; if (s < 10.0) snprintf(o, c, "%.1fs", floor(s*10.0)/10.0); else if (s < 60.0) snprintf(o, c, "%llus", (unsigned long long)floor(s)); else { unsigned long long m = (unsigned long long)floor(s/60.0); snprintf(o, c, "%llum%llus", m, (unsigned long long)floor(fmod(s,60.0))); } }
static void fmt_tok(uint64_t n, char *o, size_t c) { if (n < 1000) snprintf(o, c, "%llu", (unsigned long long)n); else if (n < 1000000) snprintf(o, c, "%lluK", (unsigned long long)((n+500)/1000)); else snprintf(o, c, "%.1fM", (double)n/1e6); }
static int mode_ci(const char *m) { return !strcmp(m,"plan")?C_PLAN:!strcmp(m,"ask")?C_BLUE:!strcmp(m,"auto")?C_GREEN:!strcmp(m,"always-approve")?C_RED:!strcmp(m,"dont-ask")?C_YELLOW:C_FG_DARK; }
static void b_fg(Buf *b, int ci) { buf_printf(b, "\x1b[38;2;%u;%u;%um", PAL[ci].r, PAL[ci].g, PAL[ci].b); }
static void b_bg(Buf *b, int ci) { buf_printf(b, "\x1b[48;2;%u;%u;%um", PAL[ci].r, PAL[ci].g, PAL[ci].b); }
static void b_rst(Buf *b) { buf_puts(b, "\x1b[0m"); }
static void b_mv(Buf *b, int r, int c) { buf_printf(b, "\x1b[%d;%dH", r, c); }
static void b_spaces(Buf *b, int n) { while (n-- > 0) buf_push_c(b, ' '); }
static void b_clip(Buf *b, const char *s, int mc, int *uc) {
    if (!s || mc <= 0) return;
    size_t len = strlen(s), i = 0; int u = 0;
    while (i < len && u < mc) { if (s[i] == '\n' || s[i] == '\r') { i++; continue; } size_t nx = utf8_next_b(s, len, i); buf_push(b, s + i, nx - i); u++; i = nx; }
    if (uc) *uc += u;
}
static void b_line(Buf *b, int r, int c, int fg, bool bd, const char *s, int mc) { b_mv(b, r, c); b_fg(b, fg); if (bd) buf_puts(b, "\x1b[1m"); b_clip(b, s, mc, NULL); b_rst(b); }
static void b_row_hl(Buf *b, int r, int x, int w, int bg) { if (w <= 0) return; b_mv(b, r, x); b_bg(b, bg); b_spaces(b, w); b_rst(b); }

static void term_enter(TuiState *t) {
    if (tcgetattr(STDIN_FILENO, &t->orig_tio) == 0) {
        t->tio_saved = true; struct termios raw = t->orig_tio;
        raw.c_iflag &= (tcflag_t)~(ICRNL|IXON|INLCR|IGNCR); raw.c_lflag &= (tcflag_t)~(ECHO|ICANON|ISIG|IEXTEN);
        raw.c_cc[VMIN] = 0; raw.c_cc[VTIME] = 0; tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw);
    }
    Buf b; buf_init(&b); if (t->alt_screen) buf_puts(&b, "\x1b[?1049h");
    buf_puts(&b, "\x1b[?25l\x1b[?2004h"); if (t->mouse_on) buf_puts(&b, "\x1b[?1000h\x1b[?1006h");
    write_all(STDOUT_FILENO, b.data, b.len); buf_free(&b);
}
static void term_leave(TuiState *t) {
    Buf b; buf_init(&b); if (t->mouse_on) buf_puts(&b, "\x1b[?1006l\x1b[?1000l");
    buf_puts(&b, "\x1b[?2004l\x1b[?25h\x1b[0m"); if (t->alt_screen) buf_puts(&b, "\x1b[?1049l");
    write_all(STDOUT_FILENO, b.data, b.len); buf_free(&b); if (t->tio_saved) tcsetattr(STDIN_FILENO, TCSAFLUSH, &t->orig_tio);
}
static void update_winsz(TuiState *t) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) { t->cols = ws.ws_col; t->rows = ws.ws_row; } else { t->cols = 80; t->rows = 24; }
    t->cols = t->cols < 20 ? 20 : t->cols; t->rows = t->rows < 10 ? 10 : t->rows;
}

static void entries_clear(TuiState *t) { for (size_t i = 0; i < t->n_entries; i++) buf_free(&t->entries[i].text); t->n_entries = 0; }
static Entry *push_entry(TuiState *t, EntryKind k) {
    if (t->n_entries >= MAX_ENTRIES) { buf_free(&t->entries[0].text); memmove(&t->entries[0], &t->entries[1], (--t->n_entries) * sizeof(Entry)); }
    if (t->n_entries == t->cap_entries) { t->cap_entries = t->cap_entries ? t->cap_entries * 2 : 64; t->entries = (Entry *)realloc(t->entries, t->cap_entries * sizeof(Entry)); }
    Entry *e = &t->entries[t->n_entries++]; memset(e, 0, sizeof(*e)); e->kind = k; buf_init(&e->text); return e;
}
static void add_notice(TuiState *t, const char *msg, int lvl) { Entry *e = push_entry(t, ENT_NOTICE); e->level = lvl; if (msg) append_cell_safe(&e->text, msg, strlen(msg)); }
static void set_toast(TuiState *t, const char *msg) { snprintf(t->toast, sizeof(t->toast), "%s", msg ? msg : ""); t->toast_until_ms = now_ms() + 3000; }
static void queue_push(TuiState *t, const char *s) { t->queue = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *)); t->queue[t->n_queue++] = bs_strdup(s); }
static void clear_imgs(TuiState *t) { for (size_t i = 0; i < t->n_pending_imgs; i++) image_attachment_free(&t->pending_imgs[i]); free(t->pending_imgs); t->pending_imgs = NULL; t->n_pending_imgs = 0; }

static const char *canonical_cmd(const char *raw) {
    static const struct { const char *a, *c; } ALIAS[] = {
        {"/?","/help"},{"/m","/model"},{"-m","/model"},{"/models","/model"},{"/clear","/new"},{"/home","/new"},{"/welcome","/new"},{"/fork","/new"},{"/exit","/quit"},{"/q","/quit"},
        {"/config","/settings"},{"/prefs","/settings"},{"/preferences","/settings"},{"/keys","/settings"},{"/cost","/usage"},{"/title","/rename"},{"/summarize","/recap"},{"/memory","/recap"},
        {"/remember","/recap"},{"/changelog","/release-notes"},{"/credits","/about"},{"/providers","/provider"},{"/img","/image"},{"/yolo","/always-approve"},{"/default","/ask"},{"/normal","/ask"},
        {"/dontask","/dont-ask"},{"/mcp","/mcps"},{"/info","/session-info"},{"/status","/session-info"},{"/log","/transcript"},{"/howto","/docs"},{"/guides","/docs"},{"/tour","/tutorial"},
        {"/onboarding","/tutorial"},{"/show-plan","/view-plan"},{"/plan-view","/view-plan"},{"/terminal-setup","/doctor"},{"/terminal-check","/doctor"},{"/terminal-info","/doctor"},{"/hooks","/doctor"},
        {"/fallbacks","/fallback"},{"/subagent","/subagents"},{"/subagent-model","/subagents"},{"/subeffort","/subagent-effort"},{"/maxagents","/max-agents"},{"/concurrency","/max-agents"},
        {"/parallel","/max-agents"},{"/parallel-agents","/max-agents"},{"/agents-dashboard","/dashboard"},{"/sessions","/dashboard"},{"/keys-help","/shortcuts"},{"/keybindings","/shortcuts"},
        {"/undo","/rewind"},{"/plugins","/skills"},{"/marketplace","/skills"},
    };
    for (size_t i = 0; i < sizeof(ALIAS) / sizeof(ALIAS[0]); i++) if (!strcmp(raw, ALIAS[i].a)) return ALIAS[i].c;
    return raw;
}

static void modal_clear(Modal *m) {
    for (size_t i = 0; i < m->n_items; i++) { free(m->items[i].label); free(m->items[i].value); free(m->items[i].hint); }
    free(m->items); for (size_t i = 0; i < m->n_tlines; i++) free(m->tlines[i]);
    free(m->tlines); buf_free(&m->input); memset(m, 0, sizeof(*m)); buf_init(&m->input);
}
static void modal_add_item(Modal *m, const char *lbl, const char *val, const char *hint, bool grp) {
    if (m->n_items == m->cap_items) { m->cap_items = m->cap_items ? m->cap_items * 2 : 16; m->items = (PickItem *)realloc(m->items, m->cap_items * sizeof(PickItem)); }
    m->items[m->n_items++] = (PickItem){bs_strdup(lbl), bs_strdup(val), bs_strdup(hint ? hint : ""), grp};
}
static void open_text_modal(TuiState *t, const char *title, const char *text) {
    modal_clear(&t->modal); t->modal.type = MODAL_TEXT; snprintf(t->modal.title, sizeof(t->modal.title), "%s", title);
    for (const char *p = text ? text : ""; *p; ) {
        const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
        Buf tmp; buf_init(&tmp); append_cell_safe(&tmp, p, len);
        t->modal.tlines = (char **)realloc(t->modal.tlines, (t->modal.n_tlines + 1) * sizeof(char *));
        t->modal.tlines[t->modal.n_tlines++] = bs_strdup(tmp.data ? tmp.data : ""); buf_free(&tmp); p = nl ? nl + 1 : p + len;
    }
    if (!t->modal.n_tlines) { t->modal.tlines = (char **)malloc(sizeof(char *)); t->modal.tlines[0] = bs_strdup(""); t->modal.n_tlines = 1; }
}
static void open_picker(TuiState *t, ModalAct act, const char *title, const char *body, bool dash) {
    modal_clear(&t->modal); t->modal.type = MODAL_PICKER; t->modal.act = act; t->modal.dashboard = dash;
    snprintf(t->modal.title, sizeof(t->modal.title), "%s", title); if (body) snprintf(t->modal.body, sizeof(t->modal.body), "%s", body);
}
static void open_yesno(TuiState *t, ModalAct act, const char *title, const char *body, const char *nl, const char *nv, const char *yl, const char *yv) {
    open_picker(t, act, title, body, false); modal_add_item(&t->modal, nl, nv, "", false); modal_add_item(&t->modal, yl, yv, "", false);
}
static void open_input_modal(TuiState *t, ModalAct act, const char *title, const char *body, const char *hint, bool secret, const char *arg) {
    modal_clear(&t->modal); t->modal.type = MODAL_INPUT; t->modal.act = act; t->modal.secret = secret;
    snprintf(t->modal.title, sizeof(t->modal.title), "%s", title);
    if (body) snprintf(t->modal.body, sizeof(t->modal.body), "%s", body);
    if (hint) snprintf(t->modal.hint, sizeof(t->modal.hint), "%s", hint);
    if (arg) snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", arg);
}

/* ---------- Worker Thread & Approval Bridge ---------- */

static void push_uiev(TuiState *t, const UiEv *src, char sb) {
    pthread_mutex_lock(&t->mu);
    if (t->n_evq == t->cap_evq) { t->cap_evq = t->cap_evq ? t->cap_evq * 2 : 32; t->evq = (UiEv *)realloc(t->evq, t->cap_evq * sizeof(UiEv)); }
    t->evq[t->n_evq++] = *src; pthread_mutex_unlock(&t->mu);
    ssize_t w = write(t->ev_pipe[1], &sb, 1); (void)w;
}
static void tui_ev_cb(const AgentUiEvent *ev, void *ctx) {
    if (!ev || !ev->kind) return;
    UiEv q = {0}; q.kind = bs_strdup(ev->kind); q.text = ev->text ? bs_strdup(ev->text) : NULL; q.tool = ev->tool ? bs_strdup(ev->tool) : NULL; q.ok = ev->ok;
    if (ev->stats) { q.stats = *ev->stats; q.has_stats = true; }
    push_uiev((TuiState *)ctx, &q, 'E');
}
static ApprovalDecision tui_approve_cb(const ApprovalRequest *req, void *ctx) {
    TuiState *t = (TuiState *)ctx; pthread_mutex_lock(&t->mu);
    snprintf(t->app_req_tool, sizeof(t->app_req_tool), "%s", req && req->tool ? req->tool : "tool");
    snprintf(t->app_req_sum, sizeof(t->app_req_sum), "%s", req && req->summary ? req->summary : "");
    snprintf(t->app_req_det, sizeof(t->app_req_det), "%s", req && req->detail ? req->detail : "");
    t->app_req = (ApprovalRequest){t->app_req_tool, t->app_req_sum, t->app_req_det, req ? req->is_network : false, req ? req->is_escalation : false};
    t->app_resolved = false; t->app_waiting = true; char b = 'A'; ssize_t w = write(t->ev_pipe[1], &b, 1); (void)w;
    while (!t->app_resolved && !(*t->cancel_ptr)) pthread_cond_wait(&t->app_cv, &t->mu);
    ApprovalDecision d = t->app_resolved ? t->app_dec : APPROVE_DENY; t->app_waiting = false; pthread_mutex_unlock(&t->mu); return d;
}
typedef struct { TuiState *t; char *prompt; ImageAttachment *imgs; size_t n_imgs; } TurnArgs;
static void *turn_worker(void *arg) {
    TurnArgs *ta = (TurnArgs *)arg; TuiState *t = ta->t; Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
    int rc = agent_run_turn(t->s, ta->prompt, ta->imgs, ta->n_imgs, &out, &code);
    buf_free(&out); free(ta->prompt); for (size_t i = 0; i < ta->n_imgs; i++) image_attachment_free(&ta->imgs[i]); free(ta->imgs); free(ta);
    UiEv q = {0}; q.is_done = true; q.rc = rc; q.code = code; push_uiev(t, &q, 'D'); return NULL;
}
static void start_turn(TuiState *t, const char *text, ImageAttachment *imgs, size_t n_imgs) {
    if (t->busy) return;
    *t->cancel_ptr = 0; t->s->ev_cb = tui_ev_cb; t->s->ev_ctx = t; t->s->tctx.approve_cb = tui_approve_cb; t->s->tctx.approve_ctx = t;
    Entry *ue = push_entry(t, ENT_USER); append_cell_safe(&ue->text, text, strlen(text));
    t->scroll_from_bottom = 0; t->busy = true; t->turn_start_ms = now_ms();
    TurnArgs *ta = (TurnArgs *)calloc(1, sizeof(*ta)); ta->t = t; ta->prompt = bs_strdup(text); ta->imgs = imgs; ta->n_imgs = n_imgs;
    pthread_attr_t attr;
    bool has_attr = (pthread_attr_init(&attr) == 0);
    if (has_attr) pthread_attr_setstacksize(&attr, 8 * 1024 * 1024);
    int prc = pthread_create(&t->worker, has_attr ? &attr : NULL, turn_worker, ta);
    if (has_attr) pthread_attr_destroy(&attr);
    if (prc == 0) t->worker_active = true;
    else {
        t->busy = false; free(ta->prompt);
        for (size_t i = 0; i < ta->n_imgs; i++) image_attachment_free(&ta->imgs[i]);
        free(ta->imgs); free(ta);
        add_notice(t, "failed to start turn thread", 2);
    }
}
static void apply_approval(TuiState *t, ApprovalDecision dec) {
    pthread_mutex_lock(&t->mu); t->app_dec = dec; t->app_resolved = true; pthread_cond_signal(&t->app_cv); pthread_mutex_unlock(&t->mu);
    if (t->modal.type == MODAL_APPROVAL) modal_clear(&t->modal);
}
static void format_tool_summary(const char *args_json, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!args_json || !*args_json) return;
    Arena a; arena_init(&a, 1024);
    Json *j = json_parse(&a, args_json, strlen(args_json), NULL, 0);
    const char *val = NULL;
    if (j && j->kind == J_OBJ) {
        static const char *const keys[] = { "path", "file_path", "pattern", "command", "query", "url", "name", "prompt", "task", "code" };
        for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]) && !val; i++) {
            const char *ks = json_str(j, keys[i], NULL);
            if (ks && *ks) val = ks;
        }
        for (size_t i = 0; !val && i < j->u.obj.len; i++) {
            if (j->u.obj.items[i].val && j->u.obj.items[i].val->kind == J_STR && j->u.obj.items[i].val->u.str.len)
                val = j->u.obj.items[i].val->u.str.s;
        }
    }
    const char *src = val ? val : args_json;
    size_t srclen = strlen(src);
    Buf clean; buf_init(&clean);
    for (size_t i = 0; i < srclen; ) {
        unsigned char uc = (unsigned char)src[i];
        if (uc == '\n' || uc == '\r' || uc == '\t') {
            if (clean.len && clean.data[clean.len - 1] != ' ') buf_push_c(&clean, ' ');
            i++;
        } else if (uc < 0x20) {
            i++;
        } else {
            size_t nx = utf8_next_b(src, srclen, i);
            buf_push(&clean, src + i, nx - i);
            i = nx;
        }
        if (clean.len >= 260) break;
    }
    const char *s = clean.data ? clean.data : "";
    while (*s == ' ') s++;
    size_t sl = strlen(s);
    if (utf8_cols(s, sl) > 60) {
        size_t end = 0;
        for (size_t c = 0; c < 57 && end < sl; c++) end = utf8_next_b(s, sl, end);
        snprintf(out, cap, "%.*s...", (int)end, s);
    } else {
        snprintf(out, cap, "%s", s);
    }
    buf_free(&clean);
    arena_free(&a);
}
static void drain_worker_events(TuiState *t) {
    char drain[128]; while (read(t->ev_pipe[0], drain, sizeof(drain)) > 0) {}
    UiEv *local = NULL; size_t n = 0; bool open_app = false; ApprovalRequest rc_app = {0}; char rt[64], rs[256], rd[1024];
    pthread_mutex_lock(&t->mu);
    if (t->n_evq > 0) { local = t->evq; n = t->n_evq; t->evq = NULL; t->n_evq = t->cap_evq = 0; }
    if (t->app_waiting && !t->app_resolved && t->modal.type != MODAL_APPROVAL) { open_app = true; snprintf(rt,sizeof(rt),"%s",t->app_req_tool); snprintf(rs,sizeof(rs),"%s",t->app_req_sum); snprintf(rd,sizeof(rd),"%s",t->app_req_det); rc_app = t->app_req; }
    pthread_mutex_unlock(&t->mu);
    for (size_t i = 0; i < n; i++) {
        UiEv *ev = &local[i];
        if (ev->is_done) {
            if (t->worker_active) { pthread_join(t->worker, NULL); t->worker_active = false; }
            t->busy = false; if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            if (t->s->tctx.todos_json && *t->s->tctx.todos_json) { Entry *pe = push_entry(t, ENT_PLAN); buf_puts(&pe->text, t->s->tctx.todos_json); }
            if (ev->rc != 0 && ev->code != LLM_OK && ev->code != LLM_INTERRUPTED) add_notice(t, llm_error_code_str(ev->code), 2);
            if (t->n_queue > 0 && !*t->cancel_ptr) { char *nxt = t->queue[0]; memmove(&t->queue[0], &t->queue[1], --t->n_queue * sizeof(char *)); start_turn(t, nxt, NULL, 0); free(nxt); }
            continue;
        }
        if (ev->has_stats) t->s->last_stats = ev->stats;
        if ((!strcmp(ev->kind, "delta") || !strcmp(ev->kind, "thinking")) && ev->text) {
            EntryKind ek = !strcmp(ev->kind, "delta") ? ENT_ASST : ENT_THOUGHT;
            Entry *last = t->n_entries ? &t->entries[t->n_entries - 1] : NULL;
            if (!last || last->kind != ek) { last = push_entry(t, ek); last->open = true; }
            append_cell_safe(&last->text, ev->text, strlen(ev->text));
        } else if (!strcmp(ev->kind, "tool_start")) {
            if (t->n_entries && t->entries[t->n_entries - 1].open) t->entries[t->n_entries - 1].open = false;
            Entry *te = push_entry(t, ENT_TOOL); snprintf(te->name, sizeof(te->name), "%s", ev->tool ? ev->tool : "tool"); if (ev->text) format_tool_summary(ev->text, te->summary, sizeof(te->summary)); te->running = true; te->ok = true;
        } else if (!strcmp(ev->kind, "tool_end")) {
            Entry *te = NULL; for (size_t k = t->n_entries; k > 0; k--) if (t->entries[k - 1].kind == ENT_TOOL && t->entries[k - 1].running) { te = &t->entries[k - 1]; break; }
            if (!te) te = push_entry(t, ENT_TOOL);
            te->running = false; te->ok = ev->ok;
            if (ev->text) { size_t len = strlen(ev->text); if (len > MAX_TOOL_OUTPUT) { append_cell_safe(&te->text, ev->text, MAX_TOOL_OUTPUT); buf_printf(&te->text, "\n... [truncated %zu bytes]", len - MAX_TOOL_OUTPUT); } else append_cell_safe(&te->text, ev->text, len); }
        } else if (!strcmp(ev->kind, "status") && ev->text) { Entry *se = push_entry(t, ENT_STATUS); append_cell_safe(&se->text, ev->text, strlen(ev->text)); }
        else if (!strcmp(ev->kind, "error") && ev->text) add_notice(t, ev->text, 2);
    }
    for (size_t i = 0; i < n; i++) { free(local[i].kind); free(local[i].text); free(local[i].tool); }
    free(local);
    if (open_app) {
        modal_clear(&t->modal); Modal *m = &t->modal; m->type = MODAL_APPROVAL; m->app_net = rc_app.is_network; m->app_esc = rc_app.is_escalation; m->app_remember = t->s->cfg.remember_tool_approvals;
        snprintf(m->app_tool,sizeof(m->app_tool),"%s",rt); snprintf(m->app_summary,sizeof(m->app_summary),"%s",rs); snprintf(m->app_detail,sizeof(m->app_detail),"%s",rd);
        const char *def = t->s->cfg.default_selected_permission ? t->s->cfg.default_selected_permission : "allow"; m->app_sel = !strcasecmp(def, "deny") ? (m->app_remember ? 2 : 1) : 0; m->app_armed_ms = now_ms() + DIALOG_ARM_MS;
    }
}

/* ---------- Transcript Wrapping, Dropdown, Images ---------- */

typedef struct { char *text; int fg, bg; bool has_bg, bold, italic; } RLine;
typedef struct { RLine *lines; size_t len, cap; } RLines;
static void rlines_push(RLines *rl, const char *txt, int fg, int bg, bool hb, bool bd, bool it) {
    if (rl->len == rl->cap) { rl->cap = rl->cap ? rl->cap * 2 : 64; rl->lines = (RLine *)realloc(rl->lines, rl->cap * sizeof(RLine)); }
    rl->lines[rl->len++] = (RLine){bs_strdup(txt ? txt : ""), fg, bg, hb, bd, it};
}
static void rlines_free(RLines *rl) { for (size_t i = 0; i < rl->len; i++) free(rl->lines[i].text); free(rl->lines); memset(rl, 0, sizeof(*rl)); }
static void wrap_lines(RLines *rl, const char *p1, const char *p2, const char *text, int w, int fg, int bg, bool hb, bool bd, bool it) {
    int cw = w - (int)utf8_cols(p1, strlen(p1)); if (cw < 8) cw = 8;
    const char *p = text ? text : ""; bool first = true;
    do {
        const char *nl = strchr(p, '\n'); size_t slen = nl ? (size_t)(nl - p) : strlen(p), off = 0;
        do {
            size_t end = off; int cols = 0; while (end < slen && cols < cw) { end = utf8_next_b(p, slen, end); cols++; }
            if (end < slen) { size_t sp = end; while (sp > off && p[sp - 1] != ' ') sp = utf8_prev_b(p, sp); if (sp > off) end = sp; }
            Buf ln; buf_init(&ln); buf_puts(&ln, first ? p1 : p2); buf_push(&ln, p + off, end - off);
            rlines_push(rl, ln.data ? ln.data : "", fg, bg, hb, bd, it); buf_free(&ln); first = false; off = end;
            while (off < slen && p[off] == ' ') off++;
        } while (off < slen);
        p = nl ? nl + 1 : p + slen;
    } while (*p);
}
static void build_transcript(TuiState *t, int w, RLines *rl) {
    t->n_spans = 0;
    for (size_t i = 0; i < t->n_entries; i++) {
        Entry *e = &t->entries[i]; bool open = t->expand_all || e->expanded, sel = (t->focus == 1 && t->sel_entry == (int)i), tog = false;
        if (rl->len > 0) rlines_push(rl, "", C_FG, C_BG, false, false, false);
        int start = (int)rl->len, sbg = sel ? C_BG_HL : C_BG; const char *txt = e->text.data ? e->text.data : "";
        if (e->kind == ENT_USER) wrap_lines(rl, " \xe2\x9d\xaf ", "   ", txt, w, C_FG, sel ? C_PB_ACT : C_BG_HL, true, false, false);
        else if (e->kind == ENT_ASST) wrap_lines(rl, "\xe2\x97\x8f ", "  ", (!*txt && e->open) ? "..." : txt, w, C_FG, sbg, sel, false, false);
        else if (e->kind == ENT_THOUGHT) {
            tog = (*txt != '\0');
            if (!open) { char m[128]; snprintf(m, sizeof(m), "%s %s (%zu bytes)  ctrl+o to expand", e->open ? SPIN[t->tick % 10] : "\xe2\x9c\xbb", e->open ? "Thinking..." : "Thought", e->text.len); rlines_push(rl, m, C_DARK5, sbg, sel, false, true); }
            else { rlines_push(rl, "\xe2\x9c\xbb Thinking", C_DARK5, sbg, sel, false, true); wrap_lines(rl, "  ", "  ", txt, w, C_DARK5, sbg, sel, false, true); }
        } else if (e->kind == ENT_TOOL) {
            tog = (*txt != '\0'); char hd[340]; snprintf(hd, sizeof(hd), "%s %s %s", e->running ? SPIN[t->tick % 10] : (e->ok ? "\xe2\x9c\x93" : "\xe2\x9c\x97"), e->name, e->summary);
            wrap_lines(rl, "", "  ", hd, w, e->ok ? C_GREEN : C_RED, sbg, sel, true, false);
            if (*txt) {
                size_t ml = open ? 4096 : (e->ok ? 3 : 6), ln = 0, tl = 0;
                for (const char *p = txt; *p; ) {
                    const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
                    if (ln < ml) {
                        bool del = len > 0 && p[0] == '-' && (len < 3 || strncmp(p, "---", 3) != 0), ins = len > 0 && p[0] == '+' && (len < 3 || strncmp(p, "+++", 3) != 0);
                        Buf one; buf_init(&one); buf_push(&one, p, len);
                        wrap_lines(rl, ln == 0 ? "  \xe2\x8e\xbf " : "    ", "    ", one.data ? one.data : "", w, del ? C_RED : ins ? C_GREEN : C_COMMENT, del ? C_DEL_BG : ins ? C_INS_BG : sbg, del || ins || sel, false, false);
                        buf_free(&one);
                    }
                    ln++; tl++; p = nl ? nl + 1 : p + len;
                }
                if (tl > ml) { char mr[96]; snprintf(mr, sizeof(mr), "    ... %zu more lines (ctrl+o / Enter to expand)", tl - ml); rlines_push(rl, mr, C_DARK3, sbg, sel, false, false); }
            }
        } else if (e->kind == ENT_PLAN) {
            rlines_push(rl, "\xe2\x98\xb0 Plan", C_PLAN, sbg, sel, true, false); Arena a; arena_init(&a, 2048); Json *arr = json_parse(&a, txt, strlen(txt), NULL, 0);
            if (arr && arr->kind == J_ARR) for (size_t k = 0; k < arr->u.arr.len; k++) { const char *st = json_str(arr->u.arr.items[k], "status", "pending"), *ct = json_str(arr->u.arr.items[k], "content", ""); wrap_lines(rl, !strcmp(st,"completed")?"  [x] ":!strcmp(st,"in_progress")?"  [~] ":"  [ ] ", "      ", ct, w, !strcmp(st,"completed")?C_COMMENT:C_FG_DARK, sbg, sel, false, false); }
            arena_free(&a);
        } else if (e->kind == ENT_NOTICE) wrap_lines(rl, e->level == 2 ? "\xe2\x9c\x97 " : e->level == 1 ? "! " : "\xc2\xb7 ", "  ", txt, w, e->level == 2 ? C_RED : e->level == 1 ? C_YELLOW : C_DARK5, sbg, sel, false, false);
        else wrap_lines(rl, "", "", txt, w, C_COMMENT, sbg, sel, false, false);
        if (t->n_spans == t->cap_spans) { t->cap_spans = t->cap_spans ? t->cap_spans * 2 : 64; t->spans = (BlockSpan *)realloc(t->spans, t->cap_spans * sizeof(BlockSpan)); }
        t->spans[t->n_spans++] = (BlockSpan){(int)i, start, (int)rl->len, tog};
    }
}
static void drop_clear(TuiState *t) {
    for (size_t i = 0; i < t->n_drop; i++) { free(t->drop[i].left); free(t->drop[i].right); free(t->drop[i].value); }
    t->n_drop = 0; t->drop_kind = DROP_NONE; t->drop_wide = false; t->drop_title[0] = '\0'; t->drop_cmd[0] = '\0'; t->drop_flags[0] = '\0';
}
static void drop_push(TuiState *t, const char *left, const char *right, const char *value) {
    t->drop = (DropRow *)realloc(t->drop, (t->n_drop + 1) * sizeof(DropRow));
    t->drop[t->n_drop++] = (DropRow){bs_strdup(left ? left : ""), bs_strdup(right ? right : ""), bs_strdup(value ? value : "")};
}
static bool cmd_has_opts(const char *name) {
    if (!name) return false;
    for (size_t i = 0; i < sizeof(COMMANDS) / sizeof(COMMANDS[0]); i++) if (!strcmp(COMMANDS[i].name, name)) return COMMANDS[i].has_opts;
    return false;
}
static bool strip_flag(char *arg, const char *flag) {
    char *p = strstr(arg, flag); if (!p) return false; size_t fl = strlen(flag);
    if ((p == arg || isspace((unsigned char)p[-1])) && (!p[fl] || isspace((unsigned char)p[fl]))) { memmove(p, p + fl, strlen(p + fl) + 1); trim_ascii(arg); return true; }
    return false;
}
static bool tokens_match(const char *h1, const char *h2, const char *h3, const char *query) {
    if (!query || !*query) return true;
    char *copy = bs_strdup(query); bool ok = true;
    for (char *p = copy; *p; ) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *tok = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        if (*p) *p++ = '\0';
        if (!((h1 && strcasestr(h1, tok)) || (h2 && strcasestr(h2, tok)) || (h3 && strcasestr(h3, tok)))) { ok = false; break; }
    }
    free(copy); return ok;
}
static void resolve_subagent_target(const AgentSession *s, char *out_prov, size_t pcap, char *out_model, size_t mcap) {
    if (s->cfg.subagent_model_mode && !strcmp(s->cfg.subagent_model_mode, "fixed") && s->cfg.subagent_model && *s->cfg.subagent_model) {
        if (!resolve_localhost_model_alias(&s->cfg, s->cfg.subagent_model, out_prov, pcap, out_model, mcap))
            split_model_target(s->cfg.subagent_model, s->provider, out_prov, pcap, out_model, mcap);
    } else {
        snprintf(out_prov, pcap, "%s", s->provider);
        snprintf(out_model, mcap, "%s", s->model);
    }
}
static bool validate_effort_for_model(TuiState *t, const char *prov, const char *model, const char *raw_arg, bool allow_inherit, char *err_msg, size_t err_cap) {
    if (!raw_arg || !*raw_arg) return true;
    if (!strcasecmp(raw_arg, "default")) return true;
    if (allow_inherit && (!strcasecmp(raw_arg, "inherit") || !strcasecmp(raw_arg, "same"))) return true;
    char eb[32];
    if (!resolve_effort(raw_arg, eb, sizeof(eb))) {
        snprintf(err_msg, err_cap, "unknown effort '%s'", raw_arg);
        return false;
    }
    char lv[8][16]; size_t nl = model_reasoning_levels(&t->s->cfg, prov, model, lv, 8);
    char disp[192]; display_model_id(&t->s->cfg, prov, model, "", disp, sizeof(disp));
    if (nl == 0) {
        snprintf(err_msg, err_cap, "%s has no configurable reasoning effort levels (use %s)", disp, allow_inherit ? "inherit/default" : "default");
        return false;
    }
    for (size_t i = 0; i < nl; i++) if (!strcmp(lv[i], eb)) return true;
    char avail[160] = "";
    for (size_t i = 0; i < nl; i++) {
        if (i > 0) strncat(avail, ", ", sizeof(avail) - strlen(avail) - 1);
        strncat(avail, lv[i], sizeof(avail) - strlen(avail) - 1);
    }
    snprintf(err_msg, err_cap, "effort '%s' not supported for %s (available: %s)", raw_arg, disp, avail);
    return false;
}
static void format_model_hint(const BsConfig *cfg, const CatalogModel *m, char *out, size_t cap) {
    char cb[24] = ""; if (m->ctx > 0) fmt_tok((uint64_t)m->ctx, cb, sizeof(cb));
    bool is_loc = is_localhost_provider(cfg, m->provider);
    snprintf(out, cap, "%s%s%s%s%s%s",
             m->provider ? m->provider : "",
             is_loc ? " \xc2\xb7 local" : "",
             cb[0] ? " \xc2\xb7 " : "", cb,
             !strcmp(m->provider ? m->provider : "", "openrouter") ? (m->paid ? " \xc2\xb7 paid" : " \xc2\xb7 free") : "",
             m->vision ? " \xc2\xb7 vision" : "");
}
static bool localhost_disp_unique(const BsConfig *cfg, const CatalogModel *models, size_t n_models, const char *disp) {
    size_t cnt = 0;
    for (size_t i = 0; i < n_models; i++) {
        if (!is_localhost_provider(cfg, models[i].provider)) continue;
        char d[192]; display_model_id(cfg, models[i].provider, models[i].id, "", d, sizeof(d));
        if (!strcmp(d, disp) && ++cnt > 1) return false;
    }
    return cnt == 1;
}
static void drop_push_models(TuiState *t, const char *qbuf, bool include_inherit, bool include_fb_presets) {
    if (include_inherit && (!qbuf[0] || tokens_match("inherit", "same as parent model", NULL, qbuf)))
        drop_push(t, "inherit", "same as parent model", "inherit");
    if (include_fb_presets) {
        if (!qbuf[0] || tokens_match("default", "restore default free chain", NULL, qbuf)) drop_push(t, "default", "restore default free chain", "default");
        if (!qbuf[0] || tokens_match("none", "disable fallbacks", NULL, qbuf)) drop_push(t, "none", "disable fallbacks", "none");
    }
    CatalogModel *models = NULL; size_t n_models = 0;
    list_all_models(&t->s->cfg, t->s->provider, &models, &n_models);
    bool *used = n_models ? (bool *)calloc(n_models, sizeof(bool)) : NULL;
    size_t ql = strlen(qbuf);
    for (int pass = 0; pass < 3; pass++) {
        if (pass < 2 && !ql) continue;
        for (size_t i = 0; i < n_models; i++) {
            if (used[i]) continue;
            const char *id = models[i].id ? models[i].id : "", *sl = strchr(id, '/');
            char disp[192]; display_model_id(&t->s->cfg, models[i].provider, id, "", disp, sizeof(disp));
            const char *dsl = strchr(disp, '/');
            bool is_loc = is_localhost_provider(&t->s->cfg, models[i].provider);
            char tags[64]; snprintf(tags, sizeof(tags), "%s %s %s",
                                    !strcmp(models[i].provider, "openrouter") ? (models[i].paid ? "paid" : "free") : "",
                                    models[i].vision ? "vision" : "", is_loc ? "local localhost" : "");
            bool hit = false;
            if (pass == 0) hit = (strcasecmp(disp, qbuf) == 0 || strcasecmp(id, qbuf) == 0);
            else if (pass == 1) hit = (strncasecmp(disp, qbuf, ql) == 0 || (dsl && strncasecmp(dsl + 1, qbuf, ql) == 0) ||
                                       strncasecmp(id, qbuf, ql) == 0 || (sl && strncasecmp(sl + 1, qbuf, ql) == 0));
            else hit = tokens_match(disp, id, models[i].provider, qbuf) || (is_loc && tokens_match(tags, disp, NULL, qbuf)) || (!is_loc && tokens_match(tags, id, NULL, qbuf));
            if (hit) {
                used[i] = true;
                char hint[160], val[256]; format_model_hint(&t->s->cfg, &models[i], hint, sizeof(hint));
                if (is_loc && localhost_disp_unique(&t->s->cfg, models, n_models, disp)) snprintf(val, sizeof(val), "%s", disp);
                else snprintf(val, sizeof(val), "%s:%s", models[i].provider, id);
                drop_push(t, disp, hint, val);
            }
        }
    }
    free(used); catalog_models_free(models, n_models);
}
static void drop_push_opt(TuiState *t, const char *qbuf, const char *lbl, const char *desc, const char *val) {
    if (!qbuf[0] || tokens_match(lbl, desc, val, qbuf)) drop_push(t, lbl, desc, val);
}
static void rebuild_dropdown(TuiState *t) {
    drop_clear(t);
    const char *p = t->prompt.data ? t->prompt.data : ""; while (*p == ' ') p++;
    const char *sp = strpbrk(p, " \t");
    if (sp && (*p == '/' || !strncmp(p, "-m ", 3) || !strncmp(p, "-m\t", 3))) {
        char raw_cmd[64]; size_t clen = (size_t)(sp - p); if (clen >= sizeof(raw_cmd)) clen = sizeof(raw_cmd) - 1;
        memcpy(raw_cmd, p, clen); raw_cmd[clen] = '\0';
        const char *cmd = canonical_cmd(raw_cmd);
        char qbuf[256]; snprintf(qbuf, sizeof(qbuf), "%s", sp + 1); trim_ascii(qbuf);
        if (!strcmp(cmd, "/model")) {
            bool so = strip_flag(qbuf, "--session");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/model");
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s", so ? "--session " : "");
            drop_push_models(t, qbuf, false, false);
            t->drop_kind = DROP_ARG; t->drop_wide = true;
            snprintf(t->drop_title, sizeof(t->drop_title), " Models (%zu match%s%s) ", t->n_drop, t->n_drop == 1 ? "" : "es", so ? " \xc2\xb7 session" : "");
        } else if (!strcmp(cmd, "/subagents")) {
            bool so = strip_flag(qbuf, "--session"), pr = !so && strip_flag(qbuf, "--project");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/subagents");
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
            for (size_t i = 0; i < t->s->cfg.n_subagent_model_opts; i++) {
                const SubagentOption *o = &t->s->cfg.subagent_model_opts[i];
                if (o->model && *o->model) {
                    const char *lbl = (o->name && *o->name) ? o->name : o->model;
                    drop_push_opt(t, qbuf, lbl, o->note ? o->note : o->model, o->model);
                }
            }
            drop_push_models(t, qbuf, true, false);
            t->drop_kind = DROP_ARG; t->drop_wide = true;
            snprintf(t->drop_title, sizeof(t->drop_title), " Subagent model (%zu match%s) ", t->n_drop, t->n_drop == 1 ? "" : "es");
        } else if (!strcmp(cmd, "/fallback")) {
            bool so = strip_flag(qbuf, "--session"), pr = !so && strip_flag(qbuf, "--project");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/fallback");
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
            drop_push_models(t, qbuf, false, true);
            t->drop_kind = DROP_ARG; t->drop_wide = true;
            snprintf(t->drop_title, sizeof(t->drop_title), " Fallback models (%zu match%s) ", t->n_drop, t->n_drop == 1 ? "" : "es");
        } else if (!strcmp(cmd, "/effort") || !strcmp(cmd, "/subagent-effort")) {
            bool sub = !strcmp(cmd, "/subagent-effort");
            bool so = strip_flag(qbuf, "--session"), pr = sub && !so && strip_flag(qbuf, "--project");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "%s", cmd);
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
            char tp[64], tm[160], disp[192], lv[8][16];
            if (sub) resolve_subagent_target(t->s, tp, sizeof(tp), tm, sizeof(tm));
            else { snprintf(tp, sizeof(tp), "%s", t->s->provider); snprintf(tm, sizeof(tm), "%s", t->s->model); }
            size_t nl = model_reasoning_levels(&t->s->cfg, tp, tm, lv, 8);
            display_model_id(&t->s->cfg, tp, tm, "", disp, sizeof(disp));
            char hint[220];
            if (nl == 0) snprintf(hint, sizeof(hint), "%s (no configurable levels)", disp);
            else snprintf(hint, sizeof(hint), "effort for %s", disp);
            if (sub) drop_push_opt(t, qbuf, "inherit", "same as parent effort", "inherit");
            else drop_push_opt(t, qbuf, "default", hint, "default");
            for (size_t i = 0; i < nl; i++) drop_push_opt(t, qbuf, lv[i], hint, lv[i]);
            t->drop_kind = DROP_ARG;
            snprintf(t->drop_title, sizeof(t->drop_title), " %s (%s)%s ", sub ? "Subagent effort" : "Effort", disp, so ? " \xc2\xb7 session" : pr ? " \xc2\xb7 project" : "");
        } else if (!strcmp(cmd, "/mode")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/mode");
            static const char *const ms[5][2] = {{"ask","asks before edits"},{"plan","read-only"},{"auto","workspace-write"},{"dont-ask","declines asks"},{"always-approve","no sandbox"}};
            for (int i = 0; i < 5; i++) if (t->s->cfg.plan_mode || strcmp(ms[i][0], "plan") != 0) drop_push_opt(t, qbuf, ms[i][0], ms[i][1], ms[i][0]);
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Mode ");
        } else if (!strcmp(cmd, "/provider")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/provider");
            drop_push_opt(t, qbuf, "openrouter", "OpenRouter API", "openrouter");
            for (size_t i = 0; i < t->s->cfg.n_providers; i++) {
                const ProviderConfig *pc = &t->s->cfg.providers[i];
                drop_push_opt(t, qbuf, pc->name, pc->base_url ? pc->base_url : "", pc->name);
            }
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Provider ");
        } else if (!strcmp(cmd, "/variant")) {
            bool so = strip_flag(qbuf, "--session"), pr = !so && strip_flag(qbuf, "--project");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/variant");
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
            static const char *const vs[4][2] = {{"off","no variant suffix"},{"nitro","throughput priority"},{"floor","lowest price"},{"exacto","tool-calling accuracy"}};
            for (size_t i = 0; i < 4; i++) drop_push_opt(t, qbuf, vs[i][0], vs[i][1], vs[i][0]);
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Variant ");
        } else if (!strcmp(cmd, "/max-agents")) {
            bool so = strip_flag(qbuf, "--session"), pr = !so && strip_flag(qbuf, "--project");
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/max-agents");
            snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
            static const char *const ma[7][2] = {{"off","default (0)"},{"1","solo (no subagents)"},{"2","up to 2 agents"},{"3","up to 3 agents"},{"4","up to 4 agents"},{"6","up to 6 agents"},{"8","up to 8 agents"}};
            for (size_t i = 0; i < 7; i++) drop_push_opt(t, qbuf, ma[i][0], ma[i][1], ma[i][0]);
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Max agents ");
        } else if (!strcmp(cmd, "/docs")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/docs");
            static const char *const ds[5][2] = {{"readme","project overview"},{"commands","all CLI & slash commands"},{"security","sandbox & privacy"},{"changelog","release notes"},{"credits","upstream credits"}};
            for (size_t i = 0; i < 5; i++) drop_push_opt(t, qbuf, ds[i][0], ds[i][1], ds[i][0]);
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Docs ");
        } else if (!strcmp(cmd, "/mouse")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/mouse");
            drop_push_opt(t, qbuf, "on", "enable mouse wheel & clicks", "on");
            drop_push_opt(t, qbuf, "off", "disable mouse capture", "off");
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Mouse ");
        } else if (!strcmp(cmd, "/sync")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/sync");
            for (size_t i = 0; i < t->s->cfg.n_peers; i++) {
                const PeerConfig *pr = &t->s->cfg.peers[i];
                drop_push_opt(t, qbuf, pr->name, pr->peerd_url ? pr->peerd_url : (pr->ssh ? pr->ssh : "peer"), pr->name);
            }
            drop_push_opt(t, qbuf, "--pull", "pull sessions from peers", "--pull");
            drop_push_opt(t, qbuf, "--push", "push sessions to peers", "--push");
            drop_push_opt(t, qbuf, "--cwd", "sync current project only", "--cwd");
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Sync ");
        } else if (!strcmp(cmd, "/image")) {
            snprintf(t->drop_cmd, sizeof(t->drop_cmd), "/image");
            drop_push_opt(t, qbuf, "clear", "remove attached images", "clear");
            t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Image ");
        }
    } else if (*p == '/' && !strchr(p, ' ')) {
        char low[64]; snprintf(low, sizeof(low), "%s", p); for (size_t i = 0; low[i]; i++) low[i] = (char)tolower((unsigned char)low[i]);
        for (int pass = 0; pass < 3; pass++) for (size_t i = 0; i < sizeof(COMMANDS)/sizeof(COMMANDS[0]); i++) {
            const char *nm = COMMANDS[i].name;
            bool m = (pass == 0) ? !strcmp(nm, low) : (pass == 1) ? (!strncmp(nm, low, strlen(low)) && strcmp(nm, low) != 0) : (low[1] && strncmp(nm, low, strlen(low)) != 0 && (strstr(nm + 1, low + 1) || strstr(COMMANDS[i].desc, low + 1)));
            if (m) drop_push(t, nm, COMMANDS[i].desc, nm);
        }
        t->drop_kind = DROP_CMD;
        snprintf(t->drop_title, sizeof(t->drop_title), " Commands ");
    }
    if (t->drop_idx >= t->n_drop) t->drop_idx = 0;
}
static bool is_img_ext(const char *p) { size_t n = strlen(p); const char *ex[] = {".png",".jpg",".jpeg",".webp",".gif"}; for (size_t i = 0; i < 5; i++) { size_t el = strlen(ex[i]); if (n >= el && strcasecmp(p + n - el, ex[i]) == 0) return true; } return false; }
static void extract_at_images(TuiState *t, const char *in, Buf *out_txt, ImageAttachment **out_imgs, size_t *out_n) {
    buf_clear(out_txt); size_t len = strlen(in);
    for (size_t i = 0; i < len; ) {
        if (in[i] == '@' && (i == 0 || isspace((unsigned char)in[i - 1]))) {
            size_t j = i + 1; char q = (j < len && (in[j] == '"' || in[j] == '\'')) ? in[j++] : 0; size_t ts = j;
            if (q) { while (j < len && in[j] != q) j++; } else { while (j < len && !isspace((unsigned char)in[j])) j++; }
            size_t te = j; if (q && j < len && in[j] == q) j++;
            char *tok = (char *)malloc(te - ts + 1); memcpy(tok, in + ts, te - ts); tok[te - ts] = '\0';
            char full[PATH_MAX]; if (tok[0] == '~' && tok[1] == '/') join_cwd_path(full, sizeof(full), getenv("HOME") ? getenv("HOME") : "", tok + 2); else join_cwd_path(full, sizeof(full), t->s->tctx.cwd, tok);
            struct stat st; ImageAttachment att; char err[128];
            if (is_img_ext(full) && stat(full, &st) == 0 && S_ISREG(st.st_mode) && load_image_attachment(full, &att, err, sizeof(err)) == 0) {
                *out_imgs = (ImageAttachment *)realloc(*out_imgs, (*out_n + 1) * sizeof(ImageAttachment)); (*out_imgs)[(*out_n)++] = att; free(tok); i = j; while (i < len && in[i] == ' ') i++; continue;
            }
            free(tok);
        }
        buf_push_c(out_txt, in[i++]);
    }
    if (out_txt->data) trim_ascii(out_txt->data);
    out_txt->len = out_txt->data ? strlen(out_txt->data) : 0;
}

/* ---------- Screen Rendering ---------- */

static void draw_box_titled(Buf *b, int x, int y, int w, int h, int bd, int bg, const char *title) {
    if (w < 2 || h < 2) return;
    int tlen = (title && *title) ? (int)utf8_cols(title, strlen(title)) : 0;
    if (tlen > w - 4) tlen = 0;
    for (int r = 0; r < h; r++) {
        b_mv(b, y + r, x);
        if (bg < 0) b_rst(b); else b_bg(b, bg);
        b_fg(b, bd);
        if (r == 0) {
            buf_puts(b, "\xe2\x95\xad");
            if (tlen > 0) {
                buf_puts(b, "\xe2\x94\x80"); b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m"); b_clip(b, title, w - 4, NULL); b_rst(b);
                if (bg >= 0) b_bg(b, bg);
                b_fg(b, bd);
                for (int c = 2 + tlen; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            } else for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            buf_puts(b, "\xe2\x95\xae");
        } else if (r == h - 1) {
            buf_puts(b, "\xe2\x95\xb0"); for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80"); buf_puts(b, "\xe2\x95\xaf");
        } else {
            buf_puts(b, "\xe2\x94\x82"); b_spaces(b, w - 2); buf_puts(b, "\xe2\x94\x82");
        }
        b_rst(b);
    }
}
static void draw_box(Buf *b, int x, int y, int w, int h, int bd, int bg) { draw_box_titled(b, x, y, w, h, bd, bg, NULL); }
static void render_status_bar(TuiState *t, Buf *b) {
    AgentSession *s = t->s; const char *mode = mode_id_name(s->tctx.mode);
    char wired[192], target[260], badge[48], via[80], ctxs[48], mpill[32], ub[24], cb[24];
    display_model_id(&s->cfg, s->provider, s->model, s->variant, wired, sizeof(wired)); snprintf(target, sizeof(target), "%s:%s", s->provider, wired);
    snprintf(badge, sizeof(badge), " %s v%s ", BS_NAME, BS_VERSION); snprintf(via, sizeof(via), " [via %s]", s->transport[0] ? s->transport : "direct");
    fmt_tok(s->last_stats.prompt_tokens + s->last_stats.completion_tokens, ub, sizeof(ub)); fmt_tok(context_window_for(&s->cfg, s->provider, s->model), cb, sizeof(cb));
    snprintf(ctxs, sizeof(ctxs), "%s/%s", ub, cb);
    typedef struct { char txt[64]; int fg; } Seg;
    Seg rseg[16]; size_t nr = 0;
    if (s->last_stats.has_stats) {
        char tb[24], sp[32], cp[16];
        if (s->last_stats.ttft_ms >= 1000.0) snprintf(tb, sizeof(tb), "%.1fs", s->last_stats.ttft_ms / 1000.0); else snprintf(tb, sizeof(tb), "%llums", (unsigned long long)(s->last_stats.ttft_ms + 0.5));
        snprintf(sp, sizeof(sp), "%.0f tok/s", s->last_stats.decode_tok_s); snprintf(cp, sizeof(cp), "%.0f%%", s->last_stats.cache_hit_pct);
        rseg[nr++] = (Seg){"TTFT ", C_COMMENT}; snprintf(rseg[nr].txt, 64, "%s", tb); rseg[nr++].fg = C_FG_DARK;
        rseg[nr++] = (Seg){" \xe2\x94\x82 ", C_GUTTER}; snprintf(rseg[nr].txt, 64, "%s", sp); rseg[nr++].fg = C_TEAL;
        rseg[nr++] = (Seg){" \xe2\x94\x82 ", C_GUTTER}; rseg[nr++] = (Seg){"cache ", C_COMMENT};
        snprintf(rseg[nr].txt, 64, "%s", cp); rseg[nr++].fg = s->last_stats.cache_hit_pct >= 70.0 ? C_GREEN : C_YELLOW;
        rseg[nr++] = (Seg){" \xe2\x94\x82 ", C_GUTTER};
    }
    if (s->cfg.max_agents > 0) {
        rseg[nr++] = (Seg){"agents ", C_COMMENT}; snprintf(rseg[nr].txt, 64, "%zu", s->cfg.max_agents); rseg[nr++].fg = C_FG_DARK;
        rseg[nr++] = (Seg){" \xe2\x94\x82 ", C_GUTTER};
    }
    rseg[nr++] = (Seg){"ctx ", C_COMMENT}; snprintf(rseg[nr].txt, 64, "%s ", ctxs); rseg[nr++].fg = C_FG_DARK;
    snprintf(mpill, sizeof(mpill), " %s ", mode); for (size_t i = 0; mpill[i]; i++) mpill[i] = (char)toupper((unsigned char)mpill[i]);
    int rw = (int)strlen(mpill); size_t rstart = 0;
    for (size_t i = 0; i < nr; i++) rw += (int)utf8_cols(rseg[i].txt, strlen(rseg[i].txt));
    while (rw + 18 > t->cols && rstart + 2 < nr) {
        rw -= (int)utf8_cols(rseg[rstart].txt, strlen(rseg[rstart].txt)); rstart++;
    }
    int max_tw = t->cols - rw - (int)strlen(badge) - (int)strlen(via) - 2, used = (int)strlen(badge) + 1;
    b_mv(b, 1, 1); b_fg(b, C_BG); b_bg(b, C_GREEN); buf_puts(b, "\x1b[1m"); buf_puts(b, badge); b_rst(b); b_bg(b, C_BG_MAIN); buf_push_c(b, ' ');
    if (max_tw >= 4) { b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m"); b_clip(b, target, max_tw, &used); b_rst(b); b_bg(b, C_BG_MAIN); }
    b_fg(b, !strcmp(s->transport,"peerd")?C_CYAN:!strcmp(s->transport,"ssh")?C_MAGENTA:C_DARK5); b_clip(b, via, t->cols - used - rw, &used);
    int pad = t->cols - used - rw; if (pad > 0) b_spaces(b, pad);
    for (size_t i = rstart; i < nr; i++) { b_fg(b, rseg[i].fg); b_clip(b, rseg[i].txt, t->cols - used, &used); }
    b_fg(b, C_BG); b_bg(b, mode_ci(mode)); buf_puts(b, "\x1b[1m"); buf_puts(b, mpill); b_rst(b); buf_puts(b, "\x1b[K");
}
static void render_welcome(TuiState *t, Buf *b, int y0, int y1) {
    int h = y1 - y0 + 1, bw = t->cols > 88 ? 88 : (t->cols < 36 ? t->cols : t->cols - 2), lrows = t->ascii_only ? 5 : 6;
    int bh = (lrows > 7 ? lrows : 7) + 4;
    if (bh > h - 1) bh = h - 1;
    if (bh < 5) return;
    int x = 1 + (t->cols - bw) / 2, y = y0 + (h > bh + 4 ? (h - bh - 4) / 3 : 0);
    draw_box(b, x, y, bw, bh, C_GUTTER, -1);
    int pad_y = (bh >= (lrows > 7 ? lrows : 7) + 4) ? 2 : 1;
    const char *const *lg = t->ascii_only ? LOGO_ASCII : LOGO;
    for (int i = 0; i < lrows && pad_y + i < bh - 1; i++) b_line(b, y + pad_y + i, x + 3, i < 3 ? C_TEAL : C_BLUE1, false, lg[i], bw - 6);
    if (bw >= 54) {
        int ix = x + (t->ascii_only ? 19 : 23), mw = x + bw - 2 - ix;
        char wired[192], l1[512];
        display_model_id(&t->s->cfg, t->s->provider, t->s->model, t->s->variant, wired, sizeof(wired));
        snprintf(l1, sizeof(l1), "%s:%s \xc2\xb7 %.*s", t->s->provider, wired, 240, t->cwd_disp);
        static const struct { const char *lbl, *key; } shortcuts[4] = {
            {"New session", "ctrl+n"}, {"Resume session", "ctrl+r"}, {"Changelog", "/changelog"}, {"Quit", "ctrl+q"}
        };
        if (pad_y < bh - 1) {
            b_mv(b, y + pad_y, ix); b_fg(b, C_FG); buf_puts(b, "\x1b[1m"); b_clip(b, BS_NAME, mw, NULL);
            b_rst(b); b_fg(b, C_DARK5); buf_puts(b, "  v"); b_clip(b, BS_VERSION, mw - 6, NULL); b_rst(b);
        }
        if (pad_y + 1 < bh - 1) b_line(b, y + pad_y + 1, ix, C_DARK5, false, l1, mw);
        for (int i = 0; i < 4 && pad_y + 3 + i < bh - 1; i++) {
            int row_y = y + pad_y + 3 + i;
            b_mv(b, row_y, ix); b_fg(b, C_FG);
            char padlbl[32]; snprintf(padlbl, sizeof(padlbl), "%-18s", shortcuts[i].lbl);
            int used = 0; b_clip(b, padlbl, mw, &used);
            if (mw - used > 0) { b_fg(b, C_DARK5); b_clip(b, shortcuts[i].key, mw - used, NULL); }
            b_rst(b);
        }
    }
    int by = y + bh + 1;
    if (by <= y1) {
        b_line(b, by++, x, C_DARK5, false, "Type a task, or /help for commands. Shift+Tab switches mode.", bw);
        if (t->s->cfg.show_tips && by <= y1) {
            b_mv(b, by++, x); b_fg(b, C_TEAL); buf_puts(b, "tip "); b_fg(b, C_DARK5);
            b_clip(b, "Shift+Tab cycles mode \xc2\xb7 ! runs shell \xc2\xb7 Ctrl+O expands \xc2\xb7 Ctrl+. shortcuts", bw - 4, NULL);
            b_rst(b);
        }
        int avail = y1 - by + 1;
        if (avail > 0) {
            RLines nl = {0};
            for (size_t i = 0; i < t->n_entries; i++) {
                if (t->entries[i].kind != ENT_NOTICE) continue;
                const char *tx = t->entries[i].text.data ? t->entries[i].text.data : "";
                int lvl = t->entries[i].level;
                int fg = lvl == 2 ? C_RED : lvl == 1 ? C_YELLOW : (strstr(tx, " -> ") ? C_TEAL : C_DARK5);
                const char *pfx = lvl == 2 ? "\xe2\x9c\x97 " : lvl == 1 ? "! " : "\xc2\xb7 ";
                wrap_lines(&nl, pfx, "  ", tx, bw, fg, -1, false, false, false);
            }
            size_t st = nl.len > (size_t)avail ? nl.len - (size_t)avail : 0;
            for (size_t i = st; i < nl.len && by <= y1; i++) b_line(b, by++, x, nl.lines[i].fg, false, nl.lines[i].text, bw);
            rlines_free(&nl);
        }
    }
}
static size_t picker_filtered_indices(const Modal *m, size_t *out, size_t cap) {
    size_t n = 0; bool filtering = m->searchable && m->input.len > 0;
    for (size_t i = 0; i < m->n_items && n < cap; i++) {
        const PickItem *it = &m->items[i];
        if (it->group) continue;
        if (filtering) {
            if (!strcmp(it->value, "__custom_model")) continue;
            if (!tokens_match(it->label, it->hint, it->value, m->input.data)) continue;
        }
        out[n++] = i;
    }
    return n;
}
static void render_modal(TuiState *t, Buf *b, int y0, int y1) {
    Modal *m = &t->modal; int mw = t->cols - 4;
    if (m->type == MODAL_TEXT) mw = mw > 108 ? 108 : (mw < 40 ? t->cols : mw);
    else if (m->type == MODAL_PICKER && m->dashboard && !t->screen_minimal) mw = t->cols - 2;
    else mw = mw > 96 ? 96 : (mw < 32 ? t->cols : mw);
    if (mw > t->cols) mw = t->cols;
    int x = 1 + (t->cols - mw) / 2, ah = y1 - y0 + 1, iw = mw - 4;
    if (m->type == MODAL_APPROVAL) {
        int mh = ah < 12 ? ah : 12, y = y1 - mh + 1, r = y + 1; draw_box(b, x, y, mw, mh, C_YELLOW, -1);
        b_line(b, r++, x + 2, C_YELLOW, true, "Permission requested", iw);
        char ln[360]; snprintf(ln, sizeof(ln), "%s %s", m->app_tool, m->app_summary); b_line(b, r++, x + 2, C_ORANGE, false, ln, iw);
        if (m->app_detail[0] && r < y + mh - 5) b_line(b, r++, x + 2, m->app_detail[0]=='+'?C_GREEN:m->app_detail[0]=='-'?C_RED:C_COMMENT, false, m->app_detail, iw);
        r++;
        if (m->app_confirm_always) {
            b_line(b, r++, x + 2, C_YELLOW, true, "Allow always for this session? y/N", iw);
            b_line(b, r++, x + 2, !m->app_yes_sel?C_TEAL:C_FG_DARK, false, !m->app_yes_sel?"\xe2\x9d\xaf No, go back (n)":"  No, go back (n)", iw);
            b_line(b, r++, x + 2, m->app_yes_sel?C_TEAL:C_FG_DARK, false, m->app_yes_sel?"\xe2\x9d\xaf Yes, allow always (y)":"  Yes, allow always (y)", iw);
        } else {
            const char *lbls[3] = {"Allow once (y)", "Allow always for this session (a)", "Deny (n)"}; int nopt = m->app_remember ? 3 : 2;
            for (int i = 0; i < nopt && r < y + mh - 2; i++) { bool sel = (i == m->app_sel); char opt[64]; snprintf(opt, sizeof(opt), "%s%s", sel?"\xe2\x9d\xaf ":"  ", (!m->app_remember && i==1)?lbls[2]:lbls[i]); b_line(b, r++, x+2, sel?C_TEAL:C_FG_DARK, sel, opt, iw); }
        }
        if (m->app_note[0] && r < y + mh - 1) b_line(b, r++, x + 2, C_YELLOW, false, m->app_note, iw);
        b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->app_confirm_always ? "y/n \xc2\xb7 Up/Down + Enter \xc2\xb7 Esc back" : "y (once) / a (always) / n (deny) \xc2\xb7 Up/Down + Enter \xc2\xb7 Esc deny", iw);
    } else if (m->type == MODAL_PICKER) {
        size_t *filt = m->n_items ? (size_t *)malloc(m->n_items * sizeof(size_t)) : NULL;
        size_t nf = filt ? picker_filtered_indices(m, filt, m->n_items) : 0;
        if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
        int mh;
        if (m->dashboard && !t->screen_minimal) mh = ah;
        else {
            int max_mh = ah > 24 ? 24 : ah;
            int want = (int)(nf ? nf : 1) + 4 + (m->body[0] ? 1 : 0) + (m->searchable ? 1 : 0);
            mh = want < 7 ? 7 : (want > max_mh ? max_mh : want);
            if (mh > ah) mh = ah;
        }
        int y = y0 + (ah - mh) / 2, r = y + 1; draw_box(b, x, y, mw, mh, C_PB_ACT, -1); b_line(b, r++, x + 2, C_TEAL, true, m->title, iw);
        if (m->body[0] && r + 3 < y + mh) b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        if (m->searchable && r + 2 < y + mh) {
            char cnt[48]; snprintf(cnt, sizeof(cnt), " (%zu/%zu)", nf, m->n_items);
            int cl = (int)strlen(cnt), qmax = iw - 10 - cl;
            b_mv(b, r, x + 2); b_fg(b, C_TEAL); buf_puts(b, "Search: ");
            if (m->input.len > 0 && m->input.data) { b_fg(b, C_FG); b_clip(b, m->input.data, qmax > 1 ? qmax : 1, NULL); }
            else { b_fg(b, C_COMMENT); b_clip(b, "type to filter...", qmax > 1 ? qmax : 1, NULL); }
            b_bg(b, C_FG_DARK); buf_push_c(b, ' '); b_rst(b);
            if (iw - cl > 10) b_line(b, r, x + 2 + iw - cl, C_DARK5, false, cnt, cl);
            r++;
        }
        int mit = (y + mh - 2) - r; if (mit < 1) mit = 1;
        if (nf == 0) {
            if (m->searchable && m->input.len > 0 && r < y + mh - 2) {
                char msg[256];
                if (m->act == ACT_MODEL) snprintf(msg, sizeof(msg), "No matches \xe2\x80\x94 press Enter to use \"%s\"", m->input.data);
                else snprintf(msg, sizeof(msg), "No matches for \"%s\"", m->input.data);
                b_line(b, r++, x + 2, C_YELLOW, false, msg, iw);
            }
        } else {
            size_t st = (m->pick_idx > (size_t)mit/2) ? m->pick_idx - (size_t)mit/2 : 0;
            if (nf > (size_t)mit && st + (size_t)mit > nf) st = nf - (size_t)mit;
            int lw = iw > 56 ? 38 : iw / 2; if (lw < 14) lw = 14;
            for (size_t fi = st; fi < nf && r < y + mh - 2; fi++) {
                PickItem *it = &m->items[filt[fi]]; bool sel = (fi == m->pick_idx);
                if (sel) b_row_hl(b, r, x + 1, mw - 2, C_BG_HL);
                b_mv(b, r, x + 2); if (sel) b_bg(b, C_BG_HL);
                b_fg(b, sel ? C_TEAL : C_DARK5); buf_puts(b, sel ? "\xe2\x9d\xaf " : "  ");
                b_fg(b, sel ? C_TEAL : C_FG); if (sel) buf_puts(b, "\x1b[1m");
                int used = 2;
                char lpad[128]; snprintf(lpad, sizeof(lpad), "%-*s", lw, it->label ? it->label : "");
                b_clip(b, lpad, iw - used, &used);
                if (it->hint && it->hint[0] && iw - used > 2) {
                    if (sel) { b_rst(b); b_bg(b, C_BG_HL); }
                    b_fg(b, sel ? C_FG_DARK : C_COMMENT); buf_push_c(b, ' '); used++;
                    b_clip(b, it->hint, iw - used, &used);
                }
                b_rst(b); r++;
            }
        }
        free(filt);
        b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->searchable ? "Type to filter \xc2\xb7 Up/Down \xc2\xb7 Enter select \xc2\xb7 Esc clear/close" : "Up/Down \xc2\xb7 PgUp/PgDn \xc2\xb7 Enter select \xc2\xb7 Esc close", iw);
    } else if (m->type == MODAL_TEXT) {
        int mh = ah > 8 ? ah - 1 : ah, y = y0 + (ah - mh) / 2, ih = mh - 4; if (ih < 1) ih = 1;
        size_t mo = m->n_tlines > (size_t)ih ? m->n_tlines - (size_t)ih : 0; if (m->text_off > mo) m->text_off = mo;
        draw_box(b, x, y, mw, mh, C_GUTTER, -1); b_line(b, y + 1, x + 2, C_TEAL, true, m->title, iw);
        for (int i = 0; i < ih && m->text_off + (size_t)i < m->n_tlines; i++) b_line(b, y + 2 + i, x + 2, C_FG, false, m->tlines[m->text_off + (size_t)i], iw);
        b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->n_tlines > (size_t)ih ? "Up/Down PgUp/PgDn wheel scroll \xc2\xb7 Esc/q close" : "Esc/q close", iw);
    } else if (m->type == MODAL_INPUT) {
        int mh = ah < 8 ? ah : 8, y = y0 + (ah - mh) / 2, r = y + 1; draw_box(b, x, y, mw, mh, C_TEAL, -1);
        b_line(b, r++, x + 2, C_TEAL, true, m->title, iw); if (m->body[0]) b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        b_mv(b, r++, x + 2); b_fg(b, C_TEAL); buf_puts(b, "\xe2\x80\xba "); b_fg(b, C_FG);
        if (m->secret) { size_t n = m->input.len > 48 ? 48 : m->input.len; for (size_t k = 0; k < n; k++) buf_puts(b, "\xe2\x80\xa2"); } else if (m->input.data) b_clip(b, m->input.data, iw - 4, NULL);
        b_bg(b, C_FG_DARK); buf_push_c(b, ' '); b_rst(b);
        if (m->err[0] && r < y + mh - 2) b_line(b, r++, x + 2, C_RED, false, m->err, iw);
        b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->hint[0] ? m->hint : "Enter submit \xc2\xb7 Esc cancel", iw);
    }
}
static void build_prompt_rows(const char *pin, size_t plen, size_t cursor, int pw, RLines *out, size_t *out_crow, size_t *out_ccol) {
    if (pw < 8) pw = 8;
    Buf cur; buf_init(&cur); size_t col = 0; bool set_cur = false;
    for (size_t k = 0; k < plen; ) {
        if (!set_cur && k == cursor) { *out_crow = out->len; *out_ccol = col; set_cur = true; }
        if (pin[k] == '\n') {
            rlines_push(out, cur.data ? cur.data : "", C_FG, C_BG, false, false, false);
            buf_clear(&cur); col = 0; k++; continue;
        }
        if ((int)col >= pw) {
            rlines_push(out, cur.data ? cur.data : "", C_FG, C_BG, false, false, false);
            buf_clear(&cur); col = 0;
            if (!set_cur && k == cursor) { *out_crow = out->len; *out_ccol = col; set_cur = true; }
        }
        size_t nx = utf8_next_b(pin, plen, k);
        buf_push(&cur, pin + k, nx - k);
        col++; k = nx;
    }
    if (!set_cur) {
        if ((int)col >= pw) { rlines_push(out, cur.data ? cur.data : "", C_FG, C_BG, false, false, false); buf_clear(&cur); col = 0; }
        *out_crow = out->len; *out_ccol = col;
    }
    rlines_push(out, cur.data ? cur.data : "", C_FG, C_BG, false, false, false);
    buf_free(&cur);
}
static void render_ui(TuiState *t) {
    Buf *b = &t->out_buf; buf_clear(b); buf_puts(b, "\x1b[?2026h");
    for (int r = 1; r <= t->rows; r++) { b_mv(b, r, 1); b_rst(b); buf_puts(b, "\x1b[K"); }
    render_status_bar(t, b);
    int pw = t->cols - 6 < 12 ? 12 : t->cols - 6; const char *pin = t->prompt.data ? t->prompt.data : ""; size_t plen = t->prompt.len;
    RLines plines = {0}; size_t crow = 0, ccol = 0;
    build_prompt_rows(pin, plen, t->cursor, pw, &plines, &crow, &ccol);
    int pmax = t->rows / 3; pmax = pmax < 3 ? 3 : pmax > 8 ? 8 : pmax;
    int vis_p = (int)plines.len < pmax ? (int)plines.len : pmax, prompt_h = vis_p + 2;
    int drop_h = (t->modal.type == MODAL_NONE && t->n_drop > 0) ? ((t->n_drop > 8 ? 8 : (int)t->n_drop) + 2) : 0;
    int busy_h = t->busy ? 1 : 0, queue_h = t->n_queue > 0 ? 1 : 0, attach_h = t->n_pending_imgs > 0 ? 1 : 0;
    int footer_y = t->rows, prompt_y = footer_y - prompt_h, attach_y = prompt_y - attach_h, queue_y = attach_y - queue_h, busy_y = queue_y - busy_h, drop_y = busy_y - drop_h, body_y0 = 2, body_y1 = drop_y - 1;
    if (body_y1 < body_y0) body_y1 = body_y0;
    t->chat_y0 = body_y0; t->chat_y1 = body_y1;
    bool has_chat = false; for (size_t i = 0; i < t->n_entries; i++) if (t->entries[i].kind != ENT_NOTICE) { has_chat = true; break; }
    if (!has_chat) render_welcome(t, b, body_y0, body_y1);
    else {
        RLines cl = {0}; build_transcript(t, t->cols - 1, &cl); t->total_chat_lines = cl.len;
        size_t bh = (size_t)(body_y1 - body_y0 + 1), max_sc = cl.len > bh ? cl.len - bh : 0;
        if (t->scroll_from_bottom > max_sc) t->scroll_from_bottom = max_sc;
        size_t end = cl.len - t->scroll_from_bottom, start = end > bh ? end - bh : 0;
        for (size_t i = start; i < end; i++) {
            RLine *rl = &cl.lines[i]; b_mv(b, body_y0 + (int)(i - start), 1); if (rl->has_bg) b_bg(b, rl->bg);
            b_fg(b, rl->fg); if (rl->bold) buf_puts(b, "\x1b[1m"); if (rl->italic) buf_puts(b, "\x1b[3m");
            int used = 0; b_clip(b, rl->text, t->cols, &used); if (rl->has_bg && used < t->cols) b_spaces(b, t->cols - used); b_rst(b);
        }
        rlines_free(&cl);
    }
    if (drop_h > 0) {
        draw_box_titled(b, 1, drop_y, t->cols, drop_h, C_PBORDER, -1, t->drop_title);
        size_t maxs = (size_t)(drop_h - 2), st = t->drop_idx > maxs / 2 ? t->drop_idx - maxs / 2 : 0;
        if (t->n_drop > maxs && st + maxs > t->n_drop) st = t->n_drop - maxs;
        int iw = t->cols - 4;
        int lw = t->drop_wide ? (iw > 72 ? 42 : iw / 2) : 20;
        if (lw < 12) lw = 12;
        for (size_t i = 0; i < maxs && st + i < t->n_drop; i++) {
            bool act = (st + i == t->drop_idx); int ry = drop_y + 1 + (int)i;
            if (act) b_row_hl(b, ry, 2, t->cols - 2, C_BG_HL);
            b_mv(b, ry, 3); if (act) b_bg(b, C_BG_HL);
            b_fg(b, act ? C_TEAL : C_DARK5); buf_puts(b, act ? "\xe2\x9d\xaf " : "  ");
            b_fg(b, C_YELLOW); if (act) buf_puts(b, "\x1b[1m");
            int used = 2;
            char lpad[128]; snprintf(lpad, sizeof(lpad), "%-*s", lw, t->drop[st + i].left);
            b_clip(b, lpad, iw - used, &used);
            if (t->drop[st + i].right && t->drop[st + i].right[0] && iw - used > 2) {
                if (act) { b_rst(b); b_bg(b, C_BG_HL); }
                b_fg(b, act ? C_FG : C_COMMENT); buf_push_c(b, ' '); used++;
                b_clip(b, t->drop[st + i].right, iw - used, &used);
            }
            b_rst(b);
        }
    }
    if (busy_h > 0) {
        char db[24]; fmt_dur(now_ms() - t->turn_start_ms, db, sizeof(db));
        b_mv(b, busy_y, 1); b_fg(b, C_COMMENT); buf_puts(b, " \xe2\x86\xb3 "); b_fg(b, C_MAGENTA); buf_printf(b, "%s ", SPIN[t->tick % 10]);
        b_fg(b, C_FG_DARK); buf_puts(b, "Working "); b_fg(b, C_COMMENT); buf_puts(b, db);
        if (t->s->last_stats.has_stats && t->s->last_stats.decode_tok_s > 0.0) { b_fg(b, C_TEAL); buf_printf(b, " \xc2\xb7 %.0f tok/s", t->s->last_stats.decode_tok_s); }
        b_fg(b, C_DARK3); buf_puts(b, " \xc2\xb7 Ctrl+C/X to stop"); b_rst(b);
    }
    if (queue_h > 0) { b_mv(b, queue_y, 1); b_fg(b, C_YELLOW); buf_printf(b, "  %zu queued \xc2\xb7 sends when turn finishes (/queue)", t->n_queue); b_rst(b); }
    if (attach_h > 0) { b_mv(b, attach_y, 1); b_fg(b, C_TEAL); buf_puts(b, "  [img] "); b_fg(b, C_FG_DARK); buf_printf(b, "%zu image(s) attached", t->n_pending_imgs); b_fg(b, C_DARK3); buf_puts(b, "   /image clear"); b_rst(b); }
    bool p_act = (t->modal.type == MODAL_NONE && t->focus == 0 && !t->busy);
    draw_box(b, 1, prompt_y, t->cols, prompt_h, p_act ? C_PB_ACT : C_PBORDER, -1);
    size_t skip = plines.len > (size_t)vis_p ? plines.len - (size_t)vis_p : 0;
    for (int i = 0; i < vis_p && skip + (size_t)i < plines.len; i++) {
        size_t idx = skip + (size_t)i;
        b_mv(b, prompt_y + 1 + i, 2);
        b_fg(b, p_act ? C_TEAL : C_DARK3); buf_puts(b, "\x1b[1m");
        buf_puts(b, idx == 0 ? " \xe2\x9d\xaf " : "   ");
        b_rst(b);
        b_fg(b, (t->modal.type == MODAL_NONE && t->focus == 0) ? C_FG : C_FG_DARK);
        b_clip(b, plines.lines[idx].text, t->cols - 6, NULL);
        b_rst(b);
    }
    char wired[192], p_left[260], p_eff[48], p_mode[32];
    display_model_id(&t->s->cfg, t->s->provider, t->s->model, t->s->variant, wired, sizeof(wired));
    snprintf(p_left, sizeof(p_left), " %s \xc2\xb7 %s ", t->s->provider, wired);
    snprintf(p_eff, sizeof(p_eff), "(%s) ", t->s->effort[0] ? t->s->effort : "default");
    const char *mname = mode_id_name(t->s->tctx.mode);
    snprintf(p_mode, sizeof(p_mode), "%s ", mname);
    int ptc = (int)utf8_cols(p_left, strlen(p_left)) + (int)utf8_cols(p_eff, strlen(p_eff)) + (int)utf8_cols(p_mode, strlen(p_mode));
    if (ptc + 4 < t->cols) {
        b_mv(b, prompt_y + prompt_h - 1, t->cols - ptc - 2);
        b_fg(b, C_TEAL); buf_puts(b, p_left);
        b_fg(b, C_COMMENT); buf_puts(b, p_eff);
        b_fg(b, mode_ci(mname)); buf_puts(b, p_mode);
        b_rst(b);
    }
    if (t->modal.type == MODAL_NONE && t->focus == 0) {
        if (crow >= skip && crow < skip + (size_t)vis_p && (int)(5 + ccol) < t->cols - 1) {
            b_mv(b, prompt_y + 1 + (int)(crow - skip), 5 + (int)ccol); b_fg(b, C_BG); b_bg(b, C_FG_DARK);
            if (t->cursor < plen && pin[t->cursor] != '\n') buf_push(b, pin + t->cursor, utf8_next_b(pin, plen, t->cursor) - t->cursor); else buf_push_c(b, ' ');
            b_rst(b);
        }
    }
    rlines_free(&plines);
    b_mv(b, footer_y, 1);
    if (t->toast[0] && now_ms() < t->toast_until_ms) b_line(b, footer_y, 2, C_YELLOW, false, t->toast, t->cols - 2);
    else {
        t->toast[0] = '\0';
        static const struct { const char *k, *d; } FH_CHAT[] = {
            {"Up/Down","select"},{"Enter","fold"},{"Ctrl+O","expand all"},{"Tab","prompt"},{"Shift+Tab","mode"},{"Ctrl+.","shortcuts"}
        };
        static const struct { const char *k, *d; } FH_PROMPT[] = {
            {"Enter","send"},{"/","commands"},{"Shift+Tab","mode"},{"Ctrl+O","blocks"},{"Tab","chat"},{"Ctrl+\\","dashboard"},{"Ctrl+.","shortcuts"}
        };
        const size_t nfh = t->focus == 1 ? 6 : 7;
        int used = 1; buf_push_c(b, ' ');
        for (size_t i = 0; i < nfh && used + 4 < t->cols; i++) {
            const char *fk = t->focus == 1 ? FH_CHAT[i].k : FH_PROMPT[i].k;
            const char *fd = t->focus == 1 ? FH_CHAT[i].d : FH_PROMPT[i].d;
            if (i == 0 && t->focus == 0 && t->busy) fd = "queue";
            if (i > 0) { b_fg(b, C_GUTTER); b_clip(b, " \xe2\x94\x82 ", t->cols - 1 - used, &used); }
            b_fg(b, C_FG_DARK); b_clip(b, fk, t->cols - 1 - used, &used);
            b_fg(b, C_COMMENT); b_clip(b, ":", t->cols - 1 - used, &used);
            b_clip(b, fd, t->cols - 1 - used, &used);
        }
        if (t->branch[0] && used + (int)strlen(t->branch) + 6 < t->cols) { b_fg(b, C_MAGENTA); buf_printf(b, "  [%s]", t->branch); }
        b_rst(b);
    }
    if (t->modal.type != MODAL_NONE) render_modal(t, b, body_y0, body_y1);
    buf_puts(b, "\x1b[?2026l"); write_all(STDOUT_FILENO, b->data, b->len);
}

/* ---------- Slash Commands & Session Actions ---------- */

static void sync_session_cfg(TuiState *t, bool su, bool sp) {
    AgentSession *s = t->s; bool ok = false, strict = false;
    char prev_prov[64]; snprintf(prev_prov, sizeof(prev_prov), "%s", s->provider);
    split_model_target(s->cfg.model, s->cfg.provider, s->provider, sizeof(s->provider), s->model, sizeof(s->model));
    snprintf(s->effort, sizeof(s->effort), "%s", s->cfg.effort ? s->cfg.effort : "");
    snprintf(s->variant, sizeof(s->variant), "%s", s->cfg.model_variant ? s->cfg.model_variant : "");
    s->tctx.mode = parse_mode_id(s->cfg.mode, &ok); s->tctx.sandbox = resolve_sandbox_preset(s->cfg.sandbox, s->tctx.mode, &strict);
    s->tctx.allow_net = s->cfg.tool_network && !strict;
    s->tctx.web_enabled = !strict && ((s->cfg.web_tools < 0) ? (!strcmp(s->provider, "openrouter")) : (s->cfg.web_tools > 0));
    if (strcmp(prev_prov, s->provider) != 0) agent_refresh_route(s);
    if (su) config_save_user(&s->cfg);
    if (sp) config_save_project(&s->cfg, s->tctx.cwd);
}
static void append_json_text(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    if (c->kind != J_ARR) return;
    for (size_t i = 0; i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i];
        const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "text") || !strcmp(ct, "input_text") || !strcmp(ct, "output_text")) {
            const char *tx = json_str(it, "text", NULL);
            if (tx && *tx) buf_puts(out, tx);
        }
    }
}
static void push_loaded_tool(TuiState *t, const char *name, const char *args_s) {
    Entry *te = push_entry(t, ENT_TOOL);
    snprintf(te->name, sizeof(te->name), "%s", (name && *name) ? name : "tool");
    if (args_s && *args_s) format_tool_summary(args_s, te->summary, sizeof(te->summary));
    te->ok = true; te->running = false;
}
static void push_loaded_asst(TuiState *t, const Json *c, const Json *tcs) {
    Buf tb; buf_init(&tb); append_json_text(c, &tb);
    if (tb.len) { Entry *e = push_entry(t, ENT_ASST); append_cell_safe(&e->text, tb.data, tb.len); }
    buf_free(&tb);
    if (c && c->kind == J_ARR) {
        for (size_t i = 0; i < c->u.arr.len; i++) {
            const Json *it = c->u.arr.items[i];
            const char *ct = json_str(it, "type", "");
            if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
                const char *nm = json_str(it, "name", json_str(it, "toolName", "tool"));
                const Json *av = json_get(it, "arguments"); if (!av) av = json_get(it, "input");
                Buf ab; buf_init(&ab);
                if (av && av->kind == J_STR && av->u.str.s) buf_puts(&ab, av->u.str.s);
                else if (av) json_write(&ab, av);
                push_loaded_tool(t, nm, ab.data);
                buf_free(&ab);
            }
        }
    } else if (tcs && tcs->kind == J_ARR) {
        for (size_t i = 0; i < tcs->u.arr.len; i++) {
            const Json *tc = tcs->u.arr.items[i], *fn = json_get(tc, "function");
            const char *nm = fn ? json_str(fn, "name", "tool") : json_str(tc, "name", "tool");
            const char *as = fn ? json_str(fn, "arguments", "") : json_str(tc, "arguments", "");
            push_loaded_tool(t, nm, as);
        }
    }
}
static void push_loaded_tool_result(TuiState *t, const Json *c, bool is_err) {
    Buf tb; buf_init(&tb); append_json_text(c, &tb);
    if (tb.len) {
        Entry *te = (t->n_entries && t->entries[t->n_entries - 1].kind == ENT_TOOL && t->entries[t->n_entries - 1].text.len == 0) ? &t->entries[t->n_entries - 1] : push_entry(t, ENT_TOOL);
        if (!te->name[0]) snprintf(te->name, sizeof(te->name), "tool");
        te->running = false; te->ok = !is_err;
        if (tb.len > MAX_TOOL_OUTPUT) { append_cell_safe(&te->text, tb.data, MAX_TOOL_OUTPUT); buf_printf(&te->text, "\n... [truncated %zu bytes]", tb.len - MAX_TOOL_OUTPUT); }
        else append_cell_safe(&te->text, tb.data, tb.len);
    }
    buf_free(&tb);
}
static int load_entry_cb(const char *line, size_t len, void *ctx) {
    TuiState *t = (TuiState *)ctx; Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    if (ev && ev->kind == J_OBJ) {
        const char *tp = json_str(ev, "type", ""); const Json *d = json_get(ev, "data");
        if (!strcmp(tp, "user/message") && d) {
            const Json *src = json_get(d, "source"), *msg = json_get(d, "message"), *c = NULL;
            if (src) { if (!strcmp(json_str(src, "kind", ""), "user")) { c = json_get(d, "content"); if (!c && msg) c = json_get(msg, "content"); } }
            else if (msg) { if (!strcmp(json_str(msg, "role", "user"), "user")) c = json_get(msg, "content"); }
            else if (!strcmp(json_str(d, "role", "user"), "user")) c = json_get(d, "content");
            Buf tb; buf_init(&tb); append_json_text(c, &tb);
            if (tb.len) { Entry *e = push_entry(t, ENT_USER); append_cell_safe(&e->text, tb.data, tb.len); }
            buf_free(&tb);
        } else if (!strcmp(tp, "assistant/message") && d) {
            const Json *msg = json_get(d, "message");
            push_loaded_asst(t, msg ? json_get(msg, "content") : json_get(d, "content"), msg ? json_get(msg, "tool_calls") : json_get(d, "tool_calls"));
        } else if (!strcmp(tp, "tool/result") && d) {
            const Json *msg = json_get(d, "message");
            push_loaded_tool_result(t, msg ? json_get(msg, "content") : json_get(d, "content"), json_bool(msg ? msg : d, "isError", false));
        } else if (!*tp) {
            const char *role = json_str(ev, "role", ""); const Json *c = json_get(ev, "content");
            if (!strcmp(role, "user") && c) {
                Buf tb; buf_init(&tb); append_json_text(c, &tb);
                if (tb.len) { Entry *e = push_entry(t, ENT_USER); append_cell_safe(&e->text, tb.data, tb.len); }
                buf_free(&tb);
            } else if (!strcmp(role, "assistant")) {
                push_loaded_asst(t, c, json_get(ev, "tool_calls"));
            } else if (!strcmp(role, "tool") && c) {
                push_loaded_tool_result(t, c, json_bool(ev, "isError", false));
            }
        }
    }
    arena_free(&a); return 0;
}
static void reset_fresh_session(TuiState *t, const char *notice) {
    AgentSession *s = t->s; for (size_t i = 0; i < s->n_history; i++) free(s->history[i]);
    free(s->history); s->history = NULL; s->n_history = s->cap_history = 0; s->seq = 0; s->total_in = 0; s->total_out = 0; s->turns = 0;
    memset(&s->last_stats, 0, sizeof(s->last_stats)); free(s->tctx.todos_json); s->tctx.todos_json = NULL; entries_clear(t); t->scroll_from_bottom = 0;
    if (!s->no_session) { gen_uuid_v4(s->session_id); session_create_file(s->session_id, s->tctx.cwd, s->provider, s->model, mode_id_name(s->tctx.mode), "tui", NULL, 0, s->session_file, sizeof(s->session_file)); }
    if (notice) add_notice(t, notice, 0);
}
static void resume_session_id(TuiState *t, const char *sid) {
    AgentSession *s = t->s; char cwd[PATH_MAX]; snprintf(cwd, sizeof(cwd), "%s", s->tctx.cwd);
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true); config_apply_env(&cfg);
    AgentSession tmp;
    int rc = agent_start(&tmp, &cfg, cwd, sid, false, false);
    config_free(&cfg);
    if (rc != 0) { add_notice(t, "resume failed", 2); return; }
    char *ex = s->extra_rules ? bs_strdup(s->extra_rules) : NULL, *ac = s->allowed_tools_csv ? bs_strdup(s->allowed_tools_csv) : NULL, *dc = s->disallowed_tools_csv ? bs_strdup(s->disallowed_tools_csv) : NULL;
    bool dws = s->disable_web_search;
    agent_shutdown(s);
    *s = tmp;
    t->s = s;
    s->tctx.cfg = &s->cfg;
    s->extra_rules = ex; s->allowed_tools_csv = ac; s->disallowed_tools_csv = dc; s->disable_web_search = dws;
    s->ev_cb = tui_ev_cb; s->ev_ctx = t; s->tctx.approve_cb = tui_approve_cb; s->tctx.approve_ctx = t; s->tctx.cancel_flag = t->cancel_ptr;
    entries_clear(t); if (s->session_file[0]) session_stream_events(s->session_file, load_entry_cb, t);
    t->scroll_from_bottom = 0; add_notice(t, "resumed session", 0);
}
static void open_keyhelp(TuiState *t, bool with_cmds) {
    Buf b; buf_init(&b);
    if (with_cmds) { buf_puts(&b, "Commands:\n"); for (size_t i = 0; i < sizeof(COMMANDS)/sizeof(COMMANDS[0]); i++) buf_printf(&b, "  %-18s %s\n", COMMANDS[i].name, COMMANDS[i].desc); buf_puts(&b, "\n"); }
    buf_puts(&b, "Shortcuts:\n"); for (size_t i = 0; i < sizeof(KEYMAP)/sizeof(KEYMAP[0]); i++) buf_printf(&b, "  %-20s %s\n", KEYMAP[i].keys, KEYMAP[i].act);
    open_text_modal(t, with_cmds ? "Help · Commands & Shortcuts" : "Keyboard & Mouse Shortcuts", b.data); buf_free(&b);
}
static void set_cfg(TuiState *t, const char *k, const char *v, bool su, bool sp, const char *okm) {
    if (!strcmp(k, "permission_mode")) {
        bool ok = false;
        if (parse_mode_id(v, &ok) == MODE_PLAN && ok && !t->s->cfg.plan_mode) { add_notice(t, "plan mode is disabled in settings", 1); return; }
    }
    Buf err; buf_init(&err);
    if (setting_apply(&t->s->cfg, k, v, sp, &err) == 0) {
        sync_session_cfg(t, su, sp);
        if (okm && *okm) { add_notice(t, okm, 0); buf_free(&err); return; }
        AgentSession *s = t->s;
        const char *scope = sp ? " [project]" : (!su ? " (this session)" : "");
        char msg[512];
        if (!strcmp(k, "default_model")) {
            char wired[192]; display_model_id(&s->cfg, s->provider, s->model, s->variant, wired, sizeof(wired));
            snprintf(msg, sizeof(msg), "model -> %s:%s%s", s->provider, wired, sp ? " [project]" : (!su ? " (this session)" : " (saved)"));
        } else if (!strcmp(k, "permission_mode")) {
            snprintf(msg, sizeof(msg), "mode -> %s", mode_id_name(s->tctx.mode));
        } else if (!strcmp(k, "provider")) {
            snprintf(msg, sizeof(msg), "provider -> %s", s->provider);
        } else if (!strcmp(k, "reasoning_effort")) {
            snprintf(msg, sizeof(msg), "effort -> %s%s", s->effort[0] ? s->effort : "default", scope);
        } else if (!strcmp(k, "model_variant")) {
            snprintf(msg, sizeof(msg), "variant -> %s%s", s->variant[0] ? s->variant : "off", scope);
        } else if (!strcmp(k, "max_agents")) {
            if (s->cfg.max_agents == 0) snprintf(msg, sizeof(msg), "max_agents -> off (0)%s", scope);
            else if (s->cfg.max_agents == 1) snprintf(msg, sizeof(msg), "max_agents -> 1 (solo)%s", scope);
            else snprintf(msg, sizeof(msg), "max_agents -> %zu%s", s->cfg.max_agents, scope);
        } else if (!strcmp(k, "subagent_model")) {
            char sm_disp[256] = "";
            if (s->cfg.subagent_model && *s->cfg.subagent_model) {
                char tp[64], tm[160], td[192]; resolve_subagent_target(s, tp, sizeof(tp), tm, sizeof(tm));
                display_model_id(&s->cfg, tp, tm, "", td, sizeof(td));
                snprintf(sm_disp, sizeof(sm_disp), "%s:%s", tp, td);
            }
            snprintf(msg, sizeof(msg), "subagent_model -> %s%s%s%s",
                     s->cfg.subagent_model_mode ? s->cfg.subagent_model_mode : "inherit",
                     sm_disp[0] ? " -> " : "", sm_disp, scope);
        } else if (!strcmp(k, "subagent_effort")) {
            snprintf(msg, sizeof(msg), "subagent_effort -> %s%s%s%s",
                     s->cfg.subagent_effort_mode ? s->cfg.subagent_effort_mode : "inherit",
                     (s->cfg.subagent_effort && *s->cfg.subagent_effort) ? " -> " : "",
                     (s->cfg.subagent_effort && *s->cfg.subagent_effort) ? s->cfg.subagent_effort : "", scope);
        } else {
            Buf vb; buf_init(&vb); setting_get(&s->cfg, k, &vb);
            snprintf(msg, sizeof(msg), "%s -> %s%s", k, vb.data ? vb.data : v, scope);
            buf_free(&vb);
        }
        add_notice(t, msg, 0);
    } else add_notice(t, err.data ? err.data : "invalid value", 2);
    buf_free(&err);
}
static void exec_slash_command(TuiState *t, const char *raw_line) {
    AgentSession *s = t->s; char *copy = bs_strdup(raw_line); trim_ascii(copy);
    char *sp = strpbrk(copy, " \t\n"); if (sp) { *sp++ = '\0'; trim_ascii(sp); }
    const char *cmd = canonical_cmd(copy); char arg[1024]; snprintf(arg, sizeof(arg), "%s", sp ? sp : "");

    if (!strcmp(cmd, "/help") || !strcmp(cmd, "/shortcuts")) open_keyhelp(t, !strcmp(cmd, "/help"));
    else if (!strcmp(cmd, "/plan") || !strcmp(cmd, "/ask") || !strcmp(cmd, "/dont-ask")) {
        if (!strcmp(cmd, "/plan") && !s->cfg.plan_mode) add_notice(t, "plan mode is disabled in settings", 1);
        else { set_cfg(t, "permission_mode", cmd + 1, false, false, NULL); if (!strcmp(cmd, "/plan") && *arg) start_turn(t, arg, NULL, 0); }
    }
    else if (!strcmp(cmd, "/auto")) set_cfg(t, "permission_mode", (s->tctx.mode == MODE_AUTO) ? "ask" : "auto", false, false, NULL);
    else if (!strcmp(cmd, "/always-approve")) { if (s->tctx.mode == MODE_ALWAYS_APPROVE) set_cfg(t, "permission_mode", "ask", false, false, NULL); else open_yesno(t, ACT_MODE, "Enable always-approve?", "Disables sandbox and approvals.", "Stay in current mode", "cancel", "Enable always-approve", "always-approve"); }
    else if (!strcmp(cmd, "/mode")) {
        if (*arg) set_cfg(t, "permission_mode", arg, false, false, NULL);
        else {
            open_picker(t, ACT_MODE, "Permission mode", NULL, false);
            const char *ms[5][2]={{"ask","asks before edits"},{"plan","read-only"},{"auto","workspace-write"},{"dont-ask","declines asks"},{"always-approve","no sandbox"}};
            for (int i=0;i<5;i++) if (s->cfg.plan_mode || strcmp(ms[i][0], "plan") != 0) modal_add_item(&t->modal,ms[i][0],ms[i][0],ms[i][1],false);
        }
    }
    else if (!strcmp(cmd, "/model")) {
        bool so = strip_flag(arg, "--session");
        if (*arg) set_cfg(t, "default_model", arg, !so, false, NULL);
        else {
            char ttl[128]; snprintf(ttl, sizeof(ttl), "Choose model%s", so ? " (this session)" : "");
            open_picker(t, ACT_MODEL, ttl, NULL, false);
            t->modal.searchable = true;
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            CatalogModel *models = NULL; size_t n_models = 0, sel_idx = 0;
            list_all_models(&s->cfg, s->provider, &models, &n_models);
            for (size_t i = 0; i < n_models; i++) {
                char disp[192], hint[160], val[256];
                display_model_id(&s->cfg, models[i].provider, models[i].id, "", disp, sizeof(disp));
                format_model_hint(&s->cfg, &models[i], hint, sizeof(hint));
                snprintf(val, sizeof(val), "%s:%s", models[i].provider, models[i].id);
                if (!strcmp(models[i].provider, s->provider) && !strcmp(models[i].id, s->model)) sel_idx = t->modal.n_items;
                modal_add_item(&t->modal, disp, val, hint, false);
            }
            catalog_models_free(models, n_models);
            modal_add_item(&t->modal, "Other model id...", "__custom_model", "enter any provider:model id", false);
            t->modal.pick_idx = sel_idx;
        }
    } else if (!strcmp(cmd, "/provider")) { if (*arg) set_cfg(t,"provider",arg,true,false,NULL); else { open_picker(t,ACT_PROVIDER,"Select provider",NULL,false); t->modal.searchable=true; modal_add_item(&t->modal,"openrouter","openrouter","OpenRouter API",false); for (size_t i=0;i<s->cfg.n_providers;i++) modal_add_item(&t->modal,s->cfg.providers[i].name,s->cfg.providers[i].name,s->cfg.providers[i].base_url?s->cfg.providers[i].base_url:"",false); } }
    else if (!strcmp(cmd, "/effort")) {
        bool so = strip_flag(arg, "--session");
        if (*arg) {
            char emsg[256];
            if (!validate_effort_for_model(t, s->provider, s->model, arg, false, emsg, sizeof(emsg))) add_notice(t, emsg, 1);
            else set_cfg(t, "reasoning_effort", arg, !so, false, NULL);
        } else {
            char disp[192], lv[8][16], body[260];
            size_t nl = model_reasoning_levels(&s->cfg, s->provider, s->model, lv, 8);
            display_model_id(&s->cfg, s->provider, s->model, "", disp, sizeof(disp));
            snprintf(body, sizeof(body), "Current: %s \xc2\xb7 model: %s%s", s->effort[0] ? s->effort : "default", disp, nl == 0 ? " (no configurable levels)" : "");
            open_picker(t, ACT_SETTINGS, "Reasoning effort", body, false);
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : "user");
            modal_add_item(&t->modal, "default", "reasoning_effort=off", "provider/model default", false);
            for (size_t i = 0; i < nl; i++) { char v[64]; snprintf(v, sizeof(v), "reasoning_effort=%.15s", lv[i]); modal_add_item(&t->modal, lv[i], v, "", false); }
        }
    }
    else if (!strcmp(cmd, "/variant")) {
        bool so = strip_flag(arg, "--session"), pr = !so && strip_flag(arg, "--project");
        if (*arg) set_cfg(t, "model_variant", arg, !so && !pr, pr, NULL);
        else {
            char body[128]; snprintf(body, sizeof(body), "Current: %s", s->variant[0] ? s->variant : "off");
            open_picker(t, ACT_SETTINGS, "Model variant", body, false);
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
            static const char *const vs[4][2] = {{"off","no variant suffix"},{"nitro","throughput priority"},{"floor","lowest price"},{"exacto","tool-calling accuracy"}};
            for (size_t i = 0; i < 4; i++) { char pv[64]; snprintf(pv, sizeof(pv), "model_variant=%s", vs[i][0]); modal_add_item(&t->modal, vs[i][0], pv, vs[i][1], false); }
        }
    } else if (!strcmp(cmd, "/fallback")) {
        bool so = strip_flag(arg, "--session"), pr = !so && strip_flag(arg, "--project");
        if (*arg) set_cfg(t, "fallback_models", arg, !so && !pr, pr, NULL);
        else {
            Buf cur, msg; buf_init(&cur); buf_init(&msg); setting_get(&s->cfg, "fallback_models", &cur);
            buf_printf(&msg, "fallback_models = %s (usage: /fallback <m1,m2|default|none> [--session|--project])", cur.data ? cur.data : "null");
            add_notice(t, msg.data, 0); buf_free(&cur); buf_free(&msg);
        }
    } else if (!strcmp(cmd, "/subagents")) {
        bool so = strip_flag(arg, "--session"), pr = !so && strip_flag(arg, "--project");
        if (*arg) set_cfg(t, "subagent_model", arg, !so && !pr, pr, NULL);
        else {
            char body[256]; snprintf(body, sizeof(body), "Current: %s%s%s", s->cfg.subagent_model_mode ? s->cfg.subagent_model_mode : "inherit", s->cfg.subagent_model ? " -> " : "", s->cfg.subagent_model ? s->cfg.subagent_model : "");
            open_picker(t, ACT_SETTINGS, "Subagent model", body, false);
            t->modal.searchable = true;
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
            modal_add_item(&t->modal, "inherit", "subagent_model=inherit", "same as parent model", false);
            for (size_t i = 0; i < s->cfg.n_subagent_model_opts; i++) {
                const SubagentOption *o = &s->cfg.subagent_model_opts[i];
                if (o->model && *o->model) { char pv[256]; snprintf(pv, sizeof(pv), "subagent_model=%s", o->model); modal_add_item(&t->modal, o->name && *o->name ? o->name : o->model, pv, o->note ? o->note : o->model, false); }
            }
            CatalogModel *models = NULL; size_t n_models = 0;
            list_all_models(&s->cfg, s->provider, &models, &n_models);
            for (size_t i = 0; i < n_models; i++) {
                char disp[192], hint[160], pv[320];
                display_model_id(&s->cfg, models[i].provider, models[i].id, "", disp, sizeof(disp));
                format_model_hint(&s->cfg, &models[i], hint, sizeof(hint));
                snprintf(pv, sizeof(pv), "subagent_model=%s:%s", models[i].provider, models[i].id);
                modal_add_item(&t->modal, disp, pv, hint, false);
            }
            catalog_models_free(models, n_models);
        }
    } else if (!strcmp(cmd, "/subagent-effort")) {
        bool so = strip_flag(arg, "--session"), pr = !so && strip_flag(arg, "--project");
        char tp[64], tm[160], disp[192], lv[8][16];
        resolve_subagent_target(s, tp, sizeof(tp), tm, sizeof(tm));
        size_t nl = model_reasoning_levels(&s->cfg, tp, tm, lv, 8);
        display_model_id(&s->cfg, tp, tm, "", disp, sizeof(disp));
        if (*arg) {
            char emsg[256];
            const char *nv = !strcasecmp(arg, "default") ? "inherit" : arg;
            if (!validate_effort_for_model(t, tp, tm, nv, true, emsg, sizeof(emsg))) add_notice(t, emsg, 1);
            else set_cfg(t, "subagent_effort", nv, !so && !pr, pr, NULL);
        } else {
            char body[280];
            snprintf(body, sizeof(body), "Current: %s%s%s \xc2\xb7 model: %s%s",
                     s->cfg.subagent_effort_mode ? s->cfg.subagent_effort_mode : "inherit",
                     s->cfg.subagent_effort ? " -> " : "",
                     s->cfg.subagent_effort ? s->cfg.subagent_effort : "",
                     disp, nl == 0 ? " (no configurable levels)" : "");
            open_picker(t, ACT_SETTINGS, "Subagent effort", body, false);
            snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
            modal_add_item(&t->modal, "inherit", "subagent_effort=inherit", "same as parent effort", false);
            for (size_t i = 0; i < nl; i++) { char pv[64]; snprintf(pv, sizeof(pv), "subagent_effort=%.15s", lv[i]); modal_add_item(&t->modal, lv[i], pv, "", false); }
        }
    }
    else if (!strcmp(cmd, "/max-agents")) {
        bool so = strip_flag(arg, "--session"), pr = strip_flag(arg, "--project");
        if (so && pr) { add_notice(t, "use either --session or --project", 1); }
        else if (!*arg) {
            char m[192];
            snprintf(m, sizeof(m), "max_agents = %zu%s \xc2\xb7 max_subagents = %zu \xc2\xb7 usage: /max-agents <n|off> [--session|--project]",
                     s->cfg.max_agents, s->cfg.max_agents == 0 ? " (off)" : s->cfg.max_agents == 1 ? " (solo)" : "", s->cfg.max_subagents);
            add_notice(t, m, 0);
        } else {
            const char *nv = (!strcasecmp(arg, "off") || !strcasecmp(arg, "default") || !strcasecmp(arg, "none")) ? "0" : arg;
            set_cfg(t, "max_agents", nv, !so && !pr, pr, NULL);
        }
    }
    else if (!strcmp(cmd, "/resume") || !strcmp(cmd, "/dashboard")) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else { bool d=!strcmp(cmd,"/dashboard"); SessionMeta *it=NULL; size_t n=0; session_list(d?NULL:s->tctx.cwd,d,40,&it,&n); open_picker(t,d?ACT_DASH:ACT_RESUME,d?"Dashboard · Sessions":"Resume session",d?"Select a session to switch into":NULL,d); t->modal.searchable=(n>0); if (!n) modal_add_item(&t->modal,"(no saved sessions)","","",false); else for (size_t i=0;i<n;i++) { char h[128]; snprintf(h,sizeof(h),"%zu turns · %s",it[i].turns,it[i].id); modal_add_item(&t->modal,it[i].title[0]?it[i].title:it[i].first_prompt,it[i].id,h,false); } free(it); } }
    else if (!strcmp(cmd, "/new") || !strcmp(cmd, "/rewind")) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else reset_fresh_session(t, !strcmp(cmd, "/new") ? "started new session" : "rewound to fresh chat (saved log preserved)"); }
    else if (!strcmp(cmd, "/compact")) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else add_notice(t, agent_compact(s) == 0 ? "compacted conversation" : "compact failed", 0); }
    else if (!strcmp(cmd, "/copy")) {
        long n=1; const char *file=NULL; char *p=strpbrk(arg," \t"); if (*arg) { if (p) { *p++='\0'; trim_ascii(p); } char *ep=NULL; long v=strtol(arg,&ep,10); if (ep!=arg&&*ep=='\0'&&v>=1) { n=v; file=(p&&*p)?p:NULL; } else file=arg; }
        const char *ans=NULL; long seen=0; for (size_t i=t->n_entries;i>0;i--) if (t->entries[i-1].kind==ENT_ASST&&t->entries[i-1].text.len>0&&++seen==n) { ans=t->entries[i-1].text.data; break; }
        if (!ans) add_notice(t,"no assistant response to copy yet",1);
        else if (file&&*file) { char fp[PATH_MAX]; join_cwd_path(fp,sizeof(fp),s->tctx.cwd,file); add_notice(t,write_atomic(fp,ans,strlen(ans),0644)==0?"wrote response":"write failed",0); }
        else { Buf b64,osc; buf_init(&b64); buf_init(&osc); b64_encode((const uint8_t*)ans,strlen(ans),&b64); buf_printf(&osc,"\x1b]52;c;%s\x07",b64.data?b64.data:""); write_all(STDOUT_FILENO,osc.data,osc.len); buf_free(&osc); buf_free(&b64); add_notice(t,"copied via OSC 52",0); }
    } else if (!strcmp(cmd, "/export")) { Buf md; buf_init(&md); if (session_export(s->session_id,s->tctx.cwd,false,&md)!=0) for (size_t i=0;i<t->n_entries;i++) buf_printf(&md,"%s\n\n",t->entries[i].text.data?t->entries[i].text.data:""); char outp[PATH_MAX],df[64]; snprintf(df,sizeof(df),"%s-session.md",BS_COMMAND); join_cwd_path(outp,sizeof(outp),s->tctx.cwd,*arg?arg:df); add_notice(t,write_atomic(outp,md.data?md.data:"",md.len,0644)==0?"exported transcript":"export failed",0); buf_free(&md); } else if (!strcmp(cmd, "/recap")) start_turn(t, "Give a short recap of this session so far: goal, what was done, what is still open, and the next step. Do not run tools.", NULL, 0);
    else if (!strcmp(cmd, "/rename")) { if (!*arg) open_input_modal(t, ACT_RENAME, "Rename session", NULL, "Enter saves · Esc cancels", false, s->session_id); else add_notice(t, session_rename(s->session_id, arg) == 0 ? "session renamed" : "rename failed", 0); }
    else if (!strcmp(cmd, "/delete")) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else open_yesno(t, ACT_DELETE, "Delete current session?", NULL, "Keep it", "no", "Delete and start fresh", "yes"); }
    else if (!strcmp(cmd, "/login")) open_input_modal(t, ACT_LOGIN, "API key", "Saved with mode 0600.", "paste key and press Enter · Esc cancels", true, s->provider);
    else if (!strcmp(cmd, "/logout")) open_yesno(t, ACT_LOGOUT, "Remove stored API key?", NULL, "Keep key", "no", "Remove key", "yes");
    else if (!strcmp(cmd, "/view-plan")) { if (!s->tctx.todos_json || !*s->tctx.todos_json) add_notice(t, "no plan yet", 1); else open_text_modal(t, "Plan", s->tctx.todos_json); }
    else if (!strcmp(cmd, "/image")) { if (!strcmp(arg,"clear")) { clear_imgs(t); add_notice(t,"image attachments cleared",0); } else if (!*arg) add_notice(t,"pass an image path: /image <path> or @file.png",0); else { ImageAttachment att; char ie[128],full[PATH_MAX]; join_cwd_path(full,sizeof(full),s->tctx.cwd,arg); if (load_image_attachment(full,&att,ie,sizeof(ie))==0) { t->pending_imgs=(ImageAttachment*)realloc(t->pending_imgs,(t->n_pending_imgs+1)*sizeof(ImageAttachment)); t->pending_imgs[t->n_pending_imgs++]=att; add_notice(t,"attached image",0); } else add_notice(t,ie[0]?ie:"image load failed",1); } }
    else if (!strcmp(cmd, "/fullscreen") || !strcmp(cmd, "/minimal")) { t->screen_minimal = !strcmp(cmd, "/minimal"); add_notice(t, t->screen_minimal ? "dashboard -> minimal" : "dashboard -> fullscreen", 0); }
    else if (!strcmp(cmd, "/mouse")) { bool nx = !strcmp(arg,"on")?true:!strcmp(arg,"off")?false:!t->mouse_on; t->mouse_on = nx; write_all(STDOUT_FILENO, nx?"\x1b[?1000h\x1b[?1006h":"\x1b[?1006l\x1b[?1000l", 16); add_notice(t, nx?"mouse capture on":"mouse capture off", 0); }
    else if (!strcmp(cmd, "/thinking")) { t->expand_all = !t->expand_all; set_toast(t, t->expand_all ? "blocks expanded" : "blocks collapsed"); }
    else if (!strcmp(cmd, "/update")) { Buf b; buf_init(&b); update_check_notice(&s->cfg, &b); add_notice(t, b.len?b.data:BS_NAME " v" BS_VERSION " is up to date", 0); buf_free(&b); }
    else if (!strcmp(cmd, "/quit")) t->running = false;
    else if (!strcmp(cmd, "/settings")) {
        open_picker(t, ACT_SETTINGS, "Settings", "Select a setting to change or toggle", false);
        modal_add_item(&t->modal, "mode", "__cmd:/mode", mode_id_name(s->tctx.mode), false);
        char mdisp[192]; display_model_id(&s->cfg, s->provider, s->model, s->variant, mdisp, sizeof(mdisp));
        modal_add_item(&t->modal, "model", "__cmd:/model", mdisp, false);
        modal_add_item(&t->modal, "provider", "__cmd:/provider", s->provider, false);
        modal_add_item(&t->modal, "effort", "__cmd:/effort", s->effort[0] ? s->effort : "default", false);
        modal_add_item(&t->modal, "variant", "__cmd:/variant", s->variant[0] ? s->variant : "off", false);
        char ma_hint[32];
        if (s->cfg.max_agents == 0) snprintf(ma_hint, sizeof(ma_hint), "off (0)");
        else if (s->cfg.max_agents == 1) snprintf(ma_hint, sizeof(ma_hint), "1 (solo)");
        else snprintf(ma_hint, sizeof(ma_hint), "%zu", s->cfg.max_agents);
        modal_add_item(&t->modal, "max_agents", "__max_agents_input", ma_hint, false);
        modal_add_item(&t->modal, "network", s->cfg.tool_network ? "tool_network=false" : "tool_network=true", s->cfg.tool_network ? "allowed (toggle)" : "blocked (toggle)", false);
        modal_add_item(&t->modal, "thinking", s->cfg.show_thinking ? "show_thinking_blocks=false" : "show_thinking_blocks=true", s->cfg.show_thinking ? "shown (toggle)" : "hidden (toggle)", false);
        modal_add_item(&t->modal, "show full JSON", "__settings_json", "inspect all settings", false);
    }
    else if (!strcmp(cmd, "/release-notes") || !strcmp(cmd, "/docs") || !strcmp(cmd, "/about")) {
        const char *fn = !strcmp(cmd,"/release-notes")?"CHANGELOG.md":!strcmp(cmd,"/about")?"CREDITS.md":!strcasecmp(arg,"commands")?"COMMANDS.md":!strcasecmp(arg,"security")?"SECURITY.md":!strcasecmp(arg,"changelog")?"CHANGELOG.md":!strcasecmp(arg,"credits")?"CREDITS.md":!strcasecmp(arg,"readme")?"README.md":NULL;
        if (!strcmp(cmd, "/docs") && !*arg) open_text_modal(t, "Bundled docs", "/docs readme\n/docs commands\n/docs security\n/docs changelog\n/docs credits\n");
        else if (!fn) add_notice(t, "unknown doc (readme, commands, security, changelog, credits)", 1);
        else { char p[PATH_MAX]; join_cwd_path(p, sizeof(p), s->tctx.cwd, fn); Buf fb; buf_init(&fb); open_text_modal(t, fn, (read_file_buf(p,256*1024,&fb)==0&&fb.data)?fb.data:BS_NAME " v" BS_VERSION "\n"); buf_free(&fb); }
    } else {
        Buf b; buf_init(&b); const char *ttl = NULL;
        if (!strcmp(cmd, "/context")) { ttl="Context"; buf_printf(&b,"context: %llu / %zu\nmodel: %s:%s\neffort: %s\ntransport: %s\nmode: %s (%s)\nnetwork: %s\nhidden: %zu paths\n",(unsigned long long)(s->last_stats.prompt_tokens+s->last_stats.completion_tokens),context_window_for(&s->cfg,s->provider,s->model),s->provider,s->model,s->effort[0]?s->effort:"default",s->transport[0]?s->transport:"direct",mode_id_name(s->tctx.mode),sandbox_preset_name(s->tctx.sandbox),s->cfg.tool_network?"allowed":"blocked",s->tctx.hidden.n_paths); }
        else if (!strcmp(cmd, "/history")) { ttl="Prompt history"; if (!t->n_history) buf_puts(&b,"no prompts yet\n"); for (size_t i=0;i<t->n_history;i++) buf_printf(&b,"%3zu  %s\n",i+1,t->history[i]); }
        else if (!strcmp(cmd, "/session-info")) { ttl="Session info"; buf_printf(&b,"id: %s\nfolder: %s\nfile: %s\nmodel: %s:%s\ntransport: %s\nmode: %s\nturns: %zu\ntokens: %llu in · %llu out\n",s->session_id,s->tctx.cwd,s->session_file,s->provider,s->model,s->transport[0]?s->transport:"direct",mode_id_name(s->tctx.mode),s->turns,(unsigned long long)s->total_in,(unsigned long long)s->total_out); }
        else if (!strcmp(cmd, "/usage")) { ttl="Usage"; if (session_usage_report(s->session_id,s->tctx.cwd,-1,false,&b)!=0) buf_printf(&b,"totals: %llu prompt · %llu completion\n",(unsigned long long)s->total_in,(unsigned long long)s->total_out); }
        else if (!strcmp(cmd, "/mcps")) { ttl="MCP servers"; if (!s->cfg.n_mcp_servers) buf_puts(&b,"none\n"); for (size_t i=0;i<s->cfg.n_mcp_servers;i++) buf_printf(&b,"%s %-18s %s\n",s->cfg.mcp_servers[i].enabled?"*":"o",s->cfg.mcp_servers[i].name,s->cfg.mcp_servers[i].url?s->cfg.mcp_servers[i].url:(s->cfg.mcp_servers[i].command?s->cfg.mcp_servers[i].command:"")); }
        else if (!strcmp(cmd, "/peers")) { ttl="Peers"; peers_status_summary(&s->cfg,&b); if (!b.len) buf_puts(&b,"no peers configured\n"); }
        else if (!strcmp(cmd, "/sync")) { ttl="Sync"; bool pl=strip_flag(arg,"--pull"),ps=strip_flag(arg,"--push"),cw=strip_flag(arg,"--cwd"); if (!pl&&!ps) pl=ps=true; peers_sync(&s->cfg,*arg?arg:NULL,pl,ps,cw?s->tctx.cwd:NULL,!cw,30,false,false,false,&b); if (!b.len) buf_puts(&b,"done\n"); }
        else if (!strcmp(cmd, "/doctor")) { ttl="Doctor"; char *k=get_api_key(&s->cfg,s->provider); buf_printf(&b,"[%c] sandbox: %s\n[%c] tool_network: %s\n[%c] %s key: %s\nfull: %s doctor\n",s->tctx.sandbox!=SANDBOX_DANGER_FULL_ACCESS?'x':'!',sandbox_preset_name(s->tctx.sandbox),!s->cfg.tool_network?'x':'!',s->cfg.tool_network?"ALLOWED":"blocked",k?'x':'!',s->provider,k?"configured":"missing",BS_COMMAND); free(k); }
        else if (!strcmp(cmd, "/skills")) { ttl="Skills"; SkillInfo *sk=NULL; size_t ns=0; discover_skills(s->tctx.cwd,s->cfg.agents_skills,&sk,&ns); buf_printf(&b,"%zu skills:\n",ns); for (size_t i=0;i<ns;i++) buf_printf(&b,"%s  %s\n",sk[i].name,sk[i].description?sk[i].description:""); free_skills(sk,ns); }
        else if (!strcmp(cmd, "/transcript")) { ttl="Transcript"; for (size_t i=0;i<t->n_entries;i++) buf_printf(&b,"%s\n\n",t->entries[i].text.data?t->entries[i].text.data:""); }
        else if (!strcmp(cmd, "/find")) { if (!*arg) add_notice(t,"usage: /find <text>",1); else { ttl="Find"; for (size_t i=0;i<t->n_entries;i++) { const char *tx=t->entries[i].text.data?t->entries[i].text.data:""; if (strcasestr(tx,arg)) buf_printf(&b,"#%zu %s\n",i+1,tx); } if (!b.len) buf_puts(&b,"no matches\n"); } }
        else if (!strcmp(cmd, "/queue")) { ttl="Queued prompts"; if (!t->n_queue) buf_puts(&b,"nothing queued\n"); for (size_t i=0;i<t->n_queue;i++) buf_printf(&b,"%3zu  %s\n",i+1,t->queue[i]); }
        else if (!strcmp(cmd, "/privacy")) { ttl="Privacy"; char base[256]; base_url_for_provider(&s->cfg,s->provider,base,sizeof(base)); BsPaths bp; bs_paths_get(&bp); buf_printf(&b,"model calls: %s (%s)\ntelemetry: none\nshell: %s\nkeys: %s\nsessions: %s\n",s->provider,base,s->cfg.tool_network?"network allowed":"sandboxed",bp.keys_file,bp.bs_home); }
        else if (!strcmp(cmd, "/tutorial")) { ttl="Quick tips"; buf_puts(&b," • Shift+Tab cycles modes.\n • !cmd runs a local shell command.\n • Ctrl+O expands/collapses blocks.\n • Prompts while busy are queued (/queue).\n • @file.png or /image <path> attaches images.\n • /compact frees context.\n"); }
        else add_notice(t, "unknown command. /help lists commands", 1);
        if (ttl) open_text_modal(t, ttl, b.data ? b.data : "");
        buf_free(&b);
    }
    free(copy);
}

/* ---------- Input Decoding & Event Loop ---------- */

enum { K_CHAR=0x1000,K_UP,K_DOWN,K_LEFT,K_RIGHT,K_HOME,K_END,K_PGUP,K_PGDN,K_DEL,K_BS,K_ENTER,K_NEWLINE,K_TAB,K_STAB,K_ESC,K_F1,K_F2,K_CTRL_A,K_CTRL_C,K_CTRL_D,K_CTRL_E,K_CTRL_K,K_CTRL_N,K_CTRL_O,K_CTRL_P,K_CTRL_Q,K_CTRL_R,K_CTRL_S,K_CTRL_T,K_CTRL_U,K_CTRL_W,K_CTRL_X,K_CTRL_BSLASH,K_CTRL_DOT,K_MW_UP,K_MW_DN,K_M_CLICK };
typedef struct { int code, mx, my; char ch[8]; size_t ch_len; } KeyEv;

static void prompt_ins(Buf *p, size_t *cur, const char *s, size_t n) {
    if (*cur > p->len) *cur = p->len;
    buf_reserve(p, n);
    if (*cur < p->len) memmove(p->data + *cur + n, p->data + *cur, p->len - *cur);
    memcpy(p->data + *cur, s, n); p->len += n; p->data[p->len] = '\0'; *cur += n;
}
static void prompt_del(Buf *p, size_t from, size_t to, size_t *cur) { if (from < to && to <= p->len) { memmove(p->data + from, p->data + to, p->len - to + 1); p->len -= (to - from); *cur = from; } }

static void submit_prompt(TuiState *t) {
    const char *raw = t->prompt.data ? t->prompt.data : ""; char *tr = bs_strdup(raw); trim_ascii(tr);
    if (!*tr) { free(tr); return; }
    t->history = (char **)realloc(t->history, (t->n_history + 1) * sizeof(char *)); t->history[t->n_history++] = bs_strdup(raw);
    t->hist_idx = -1; buf_clear(&t->hist_draft); buf_clear(&t->prompt); t->cursor = 0; rebuild_dropdown(t);
    if (tr[0] == '!') {
        const char *sh = tr + 1; while (*sh == ' ') sh++;
        if (*sh) { Buf out, hdr; buf_init(&out); buf_init(&hdr); int ec = 0; run_sandboxed_cmd(sh, t->s->tctx.cwd, SANDBOX_DANGER_FULL_ACCESS, true, &t->s->tctx.hidden, 30000, t->cancel_ptr, &out, &ec); buf_printf(&hdr, "$ %s (exit %d)", sh, ec); open_text_modal(t, hdr.data, out.data ? out.data : ""); buf_free(&hdr); buf_free(&out); }
        free(tr); return;
    }
    if (tr[0] == '/' || !strcmp(tr, "-m") || !strncmp(tr, "-m ", 3)) { exec_slash_command(t, tr); free(tr); return; }
    Buf clean; buf_init(&clean); ImageAttachment *imgs = t->pending_imgs; size_t ni = t->n_pending_imgs; t->pending_imgs = NULL; t->n_pending_imgs = 0;
    extract_at_images(t, tr, &clean, &imgs, &ni);
    if (t->busy) { queue_push(t, clean.data ? clean.data : tr); set_toast(t, "queued prompt"); for (size_t i=0;i<ni;i++) image_attachment_free(&imgs[i]); free(imgs); }
    else start_turn(t, clean.data ? clean.data : tr, imgs, ni);
    buf_free(&clean); free(tr);
}
static void resolve_app_hotkey(TuiState *t, char hc, uint64_t now) {
    Modal *m = &t->modal;
    if (m->app_confirm_always) { m->app_confirm_always = false; if (hc == 'y') apply_approval(t, APPROVE_ALWAYS); }
    else if (hc == 'y') apply_approval(t, APPROVE_ONCE);
    else if (hc == 'n') apply_approval(t, APPROVE_DENY);
    else if (hc == 'a' && m->app_remember) { m->app_confirm_always = true; m->app_yes_sel = false; m->app_from_key = true; m->app_armed_ms = now + DIALOG_ARM_MS; }
}
static void app_type_char(TuiState *t, char ch) {
    t->modal.app_typed = true; snprintf(t->modal.app_note, sizeof(t->modal.app_note), "typing goes to the input box");
    prompt_ins(&t->prompt, &t->cursor, &ch, 1);
}
static void handle_modal_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal; uint64_t now = now_ms();
    if (m->type == MODAL_APPROVAL) {
        uint64_t win = t->s->cfg.approval_key_window_ms > 5000 ? 5000 : t->s->cfg.approval_key_window_ms;
        if (k->code == K_ESC) { if (m->app_confirm_always) { m->app_confirm_always = false; m->app_hot_ch = 0; } else apply_approval(t, APPROVE_DENY); }
        else if (k->code == K_UP || k->code == K_DOWN) { m->app_typed = false; m->app_note[0] = '\0'; if (m->app_confirm_always) m->app_yes_sel = !m->app_yes_sel; else { int n = m->app_remember ? 3 : 2; m->app_sel = (k->code == K_UP) ? (m->app_sel + n - 1) % n : (m->app_sel + 1) % n; } }
        else if (k->code == K_ENTER) {
            if (m->app_hot_ch) { char hc = m->app_hot_ch; m->app_hot_ch = 0; resolve_app_hotkey(t, hc, now); }
            else if (m->app_confirm_always) { if (now >= m->app_armed_ms) { bool y = m->app_yes_sel; m->app_confirm_always = false; if (y) apply_approval(t, APPROVE_ALWAYS); } }
            else if (!m->app_typed && !t->prompt.len) {
                ApprovalDecision d = m->app_remember ? (m->app_sel == 0 ? APPROVE_ONCE : m->app_sel == 1 ? APPROVE_ALWAYS : APPROVE_DENY) : (m->app_sel == 0 ? APPROVE_ONCE : APPROVE_DENY);
                if (d == APPROVE_ALWAYS) { m->app_confirm_always = true; m->app_yes_sel = false; m->app_from_key = false; m->app_armed_ms = now + DIALOG_ARM_MS; } else apply_approval(t, d);
            } else if (t->prompt.len) { queue_push(t, t->prompt.data); buf_clear(&t->prompt); t->cursor = 0; set_toast(t, "queued prompt"); }
        } else if (k->code == K_CHAR && k->ch_len == 1) {
            char ch = k->ch[0];
            if (m->app_hot_ch) { char pr = m->app_hot_ch; m->app_hot_ch = 0; if (m->app_confirm_always && m->app_from_key) { app_type_char(t, 'a'); m->app_confirm_always = false; } app_type_char(t, pr); app_type_char(t, ch); }
            else if (m->app_confirm_always) {
                if (now >= m->app_armed_ms && (ch == 'y' || ch == 'n')) { if (!win) { m->app_confirm_always = false; if (ch == 'y') apply_approval(t, APPROVE_ALWAYS); } else { m->app_hot_ch = ch; m->app_hot_exp_ms = now + win; snprintf(m->app_note, sizeof(m->app_note), ch=='y'?"y: allow always...":"n: back..."); } }
                else { bool fk = m->app_from_key; m->app_confirm_always = false; if (fk) app_type_char(t, 'a'); app_type_char(t, ch); }
            } else if (!m->app_typed && !t->prompt.len && now >= m->app_armed_ms && (ch == 'y' || ch == 'n' || (ch == 'a' && m->app_remember))) {
                if (!win) resolve_app_hotkey(t, ch, now); else { m->app_hot_ch = ch; m->app_hot_exp_ms = now + win; snprintf(m->app_note, sizeof(m->app_note), ch=='y'?"y: allow once...":ch=='a'?"a: allow always?...":"n: deny..."); }
            } else app_type_char(t, ch);
        } else if (k->code == K_BS && t->cursor > 0) prompt_del(&t->prompt, utf8_prev_b(t->prompt.data, t->cursor), t->cursor, &t->cursor);
    } else if (m->type == MODAL_TEXT) {
        size_t st = (size_t)(t->rows > 10 ? t->rows - 6 : 4);
        if (k->code == K_ESC || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'q')) modal_clear(m);
        else if ((k->code == K_UP || k->code == K_MW_UP || (k->code == K_CHAR && k->ch[0] == 'k')) && m->text_off > 0) m->text_off--;
        else if (k->code == K_DOWN || k->code == K_MW_DN || (k->code == K_CHAR && k->ch[0] == 'j')) m->text_off++;
        else if (k->code == K_PGUP || k->code == K_CTRL_U) m->text_off = m->text_off > st ? m->text_off - st : 0;
        else if (k->code == K_PGDN || k->code == K_CTRL_D) m->text_off += st;
    } else if (m->type == MODAL_PICKER) {
        size_t *filt = m->n_items ? (size_t *)malloc(m->n_items * sizeof(size_t)) : NULL;
        size_t nf = filt ? picker_filtered_indices(m, filt, m->n_items) : 0;
        if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
        if (k->code == K_ESC) {
            if (m->searchable && m->input.len > 0) { buf_clear(&m->input); m->pick_idx = 0; }
            else modal_clear(m);
        } else if (m->searchable && k->code == K_BS) {
            if (m->input.len > 0) { m->input.len = utf8_prev_b(m->input.data, m->input.len); m->input.data[m->input.len] = '\0'; m->pick_idx = 0; }
        } else if (m->searchable && k->code == K_CTRL_U) {
            buf_clear(&m->input); m->pick_idx = 0;
        } else if (m->searchable && k->code == K_CHAR) {
            buf_push(&m->input, k->ch, k->ch_len); m->pick_idx = 0;
        } else if (k->code == K_UP && m->pick_idx > 0) m->pick_idx--;
        else if (k->code == K_DOWN && m->pick_idx + 1 < nf) m->pick_idx++;
        else if (k->code == K_PGUP) m->pick_idx = m->pick_idx > 8 ? m->pick_idx - 8 : 0;
        else if (k->code == K_PGDN && nf) m->pick_idx = m->pick_idx + 8 < nf ? m->pick_idx + 8 : nf - 1;
        else if (k->code == K_ENTER && (nf > 0 || (m->searchable && m->act == ACT_MODEL && m->input.len > 0))) {
            char *val = (nf > 0) ? bs_strdup(m->items[filt[m->pick_idx]].value) : bs_strdup(m->input.data);
            char act_arg[160]; snprintf(act_arg, sizeof(act_arg), "%s", m->act_arg); ModalAct act = m->act; modal_clear(m);
            if (*val) {
                if (act == ACT_MODE || act == ACT_CYCLE_ALWAYS) { if (!strcmp(val,"cancel")) { if (act == ACT_CYCLE_ALWAYS) set_cfg(t,"permission_mode","ask",false,false,NULL); } else set_cfg(t,"permission_mode",val,false,false,NULL); }
                else if (act == ACT_MODEL) {
                    if (!strcmp(val, "__custom_model")) open_input_modal(t, ACT_MODEL_CUSTOM, "Custom model id", NULL, "provider:model or model id \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, act_arg);
                    else { bool so = !strcmp(act_arg, "session"); set_cfg(t, "default_model", val, !so, false, NULL); }
                } else if (act == ACT_PROVIDER) set_cfg(t,"provider",val,true,false,NULL);
                else if (act == ACT_RESUME || act == ACT_DASH) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else resume_session_id(t, val); }
                else if (act == ACT_DELETE && !strcmp(val,"yes")) { if (t->busy) add_notice(t, "agent is busy — cancel turn first", 1); else { session_delete(t->s->session_id,t->s->tctx.cwd); reset_fresh_session(t,"deleted session"); } }
                else if (act == ACT_LOGOUT && !strcmp(val,"yes")) { remove_api_key(t->s->provider,false); add_notice(t,"removed API key",0); }
                else if (act == ACT_SETTINGS) {
                    if (!strcmp(val, "__settings_json")) { Buf sb; buf_init(&sb); setting_show_all(&t->s->cfg, &sb); open_text_modal(t, "Settings (JSON)", sb.data ? sb.data : "{}"); buf_free(&sb); }
                    else if (!strcmp(val, "__max_agents_input")) open_input_modal(t, ACT_MAX_AGENTS, "Max agents", "0 or off = default, 1 = solo (no subagents), >1 = max concurrent.", "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
                    else if (!strncmp(val, "__cmd:", 6)) exec_slash_command(t, val + 6);
                    else { char *eq = strchr(val,'='); if (eq) { *eq='\0'; bool so = !strcmp(act_arg, "session"), pr = !strcmp(act_arg, "project"); set_cfg(t, val, eq + 1, !so && !pr, pr, NULL); } }
                }
            }
            free(val);
        }
        free(filt);
    } else if (m->type == MODAL_INPUT) {
        if (k->code == K_ESC) modal_clear(m); else if (k->code == K_BS && m->input.len > 0) { m->input.len = utf8_prev_b(m->input.data, m->input.len); m->input.data[m->input.len] = '\0'; }
        else if (k->code == K_CHAR) buf_push(&m->input, k->ch, k->ch_len);
        else if (k->code == K_ENTER) {
            char *val = bs_strdup(m->input.data?m->input.data:""); trim_ascii(val); ModalAct act = m->act; char arg[160]; snprintf(arg,sizeof(arg),"%s",m->act_arg);
            if (!*val) { snprintf(m->err, sizeof(m->err), "value cannot be empty"); free(val); return; }
            if (act == ACT_MAX_AGENTS) {
                const char *nv = (!strcasecmp(val, "off") || !strcasecmp(val, "default") || !strcasecmp(val, "none")) ? "0" : val;
                bool ok_num = (*nv != '\0');
                for (size_t i = 0; nv[i]; i++) if (!isdigit((unsigned char)nv[i])) { ok_num = false; break; }
                if (!ok_num) { snprintf(m->err, sizeof(m->err), "enter a non-negative integer or off"); free(val); return; }
                modal_clear(m);
                set_cfg(t, "max_agents", nv, true, false, NULL);
            } else {
                modal_clear(m);
                if (act == ACT_LOGIN) add_notice(t, save_api_key(arg, val) == 0 ? "API key saved" : "save failed", 0);
                else if (act == ACT_RENAME) add_notice(t, session_rename(arg, val) == 0 ? "session renamed" : "rename failed", 0);
                else if (act == ACT_MODEL_CUSTOM) { bool so = !strcmp(arg, "session"); set_cfg(t, "default_model", val, !so, false, NULL); }
            }
            free(val);
        }
    }
}

static bool parse_next_key(const unsigned char *buf, size_t *pos, size_t len, KeyEv *ev, bool *paste) {
    static const struct { const char *seq; int code; } CSIS[] = {
        {"\x1b[A",K_UP},{"\x1b[B",K_DOWN},{"\x1b[C",K_RIGHT},{"\x1b[D",K_LEFT},{"\x1b[H",K_HOME},{"\x1b[1~",K_HOME},{"\x1b[F",K_END},{"\x1b[4~",K_END},
        {"\x1b[5~",K_PGUP},{"\x1b[6~",K_PGDN},{"\x1b[3~",K_DEL},{"\x1b[Z",K_STAB},{"\x1b[11~",K_F1},{"\x1b[12~",K_F2},{"\x1b[13;2u",K_NEWLINE},{"\x1b[46;5u",K_CTRL_DOT},{"\x1b[27;5;46~",K_CTRL_DOT},
    };
    static const int CM[32] = { [1]=K_CTRL_A,[3]=K_CTRL_C,[4]=K_CTRL_D,[5]=K_CTRL_E,[8]=K_BS,[9]=K_TAB,[10]=K_NEWLINE,[11]=K_CTRL_K,[13]=K_ENTER,[14]=K_CTRL_N,[15]=K_CTRL_O,[16]=K_CTRL_P,[17]=K_CTRL_Q,[18]=K_CTRL_R,[19]=K_CTRL_S,[20]=K_CTRL_T,[21]=K_CTRL_U,[23]=K_CTRL_W,[24]=K_CTRL_X,[28]=K_CTRL_BSLASH };
    while (*pos < len) {
        memset(ev, 0, sizeof(*ev)); unsigned char c = buf[*pos];
        if (c == 0x1b) {
            if (*pos + 1 < len && buf[*pos + 1] == '[') {
                if (*pos + 6 <= len && !memcmp(buf + *pos, "\x1b[200~", 6)) { *paste = true; *pos += 6; continue; }
                if (*pos + 6 <= len && !memcmp(buf + *pos, "\x1b[201~", 6)) { *paste = false; *pos += 6; continue; }
                if (*pos + 3 < len && buf[*pos + 2] == '<') {
                    size_t j = *pos + 3; while (j < len && buf[j] != 'M' && buf[j] != 'm') j++;
                    if (j >= len) return false;
                    int mb = 0, mx = 1, my = 1; sscanf((const char *)buf + *pos + 3, "%d;%d;%d", &mb, &mx, &my); *pos = j + 1; ev->mx = mx; ev->my = my;
                    if (mb == 64) ev->code = K_MW_UP; else if (mb == 65) ev->code = K_MW_DN; else if ((mb & 3) == 0 && buf[j] == 'M') ev->code = K_M_CLICK; else continue;
                    return true;
                }
                size_t j = *pos + 2; while (j < len && !(buf[j] >= '@' && buf[j] <= '~')) j++;
                if (j >= len) return false;
                size_t sl = j - *pos + 1; const char *sq = (const char *)buf + *pos; *pos = j + 1; ev->code = K_ESC;
                for (size_t i = 0; i < sizeof(CSIS)/sizeof(CSIS[0]); i++) if (strlen(CSIS[i].seq) == sl && !memcmp(sq, CSIS[i].seq, sl)) { ev->code = CSIS[i].code; break; }
                return true;
            }
            if (*pos + 2 < len && buf[*pos + 1] == 'O') { char f = (char)buf[*pos + 2]; *pos += 3; ev->code = f=='A'?K_UP:f=='B'?K_DOWN:f=='C'?K_RIGHT:f=='D'?K_LEFT:f=='H'?K_HOME:f=='F'?K_END:f=='P'?K_F1:f=='Q'?K_F2:K_ESC; return true; }
            if (*pos + 1 < len && (buf[*pos + 1] == '\r' || buf[*pos + 1] == '\n')) { *pos += 2; ev->code = K_NEWLINE; return true; }
            *pos += 1; ev->code = K_ESC; return true;
        }
        if (*paste && (c == '\r' || c == '\n')) { *pos += 1; ev->code = K_NEWLINE; return true; }
        *pos += 1; if (c == 0x7f) { ev->code = K_BS; return true; }
        if (c < 0x20) { if (CM[c]) { ev->code = CM[c]; return true; } continue; }
        size_t st = *pos - 1, en = utf8_next_b((const char *)buf, len, st);
        ev->ch_len = (en - st > 7) ? 7 : (en - st); memcpy(ev->ch, buf + st, ev->ch_len); *pos = en; ev->code = K_CHAR; return true;
    }
    return false;
}

static void handle_key(TuiState *t, const KeyEv *k) {
    if (t->modal.type != MODAL_NONE) { handle_modal_key(t, k); return; }
    switch (k->code) {
    case K_CTRL_Q: t->running = false; return;
    case K_CTRL_D: if (t->focus == 1) t->scroll_from_bottom = t->scroll_from_bottom > 10 ? t->scroll_from_bottom - 10 : 0; else if (!t->prompt.len) t->running = false; return;
    case K_CTRL_C: { uint64_t now = now_ms(); if (t->prompt.len) { buf_clear(&t->prompt); t->cursor = 0; rebuild_dropdown(t); set_toast(t, "cleared"); } else if (t->busy) { *t->cancel_ptr = 1; set_toast(t, "stopping turn..."); } else if (now - t->last_ctrlc_ms <= CTRLC_QUIT_MS) t->running = false; else { t->last_ctrlc_ms = now; set_toast(t, "press Ctrl+C again to quit"); } return; }
    case K_CTRL_X: if (t->busy) { *t->cancel_ptr = 1; set_toast(t, "stopping turn..."); } else open_keyhelp(t, false); return;
    case K_F1: case K_CTRL_DOT: open_keyhelp(t, false); return;
    case K_F2: exec_slash_command(t, "/settings"); return;
    case K_CTRL_O: case K_CTRL_E: t->expand_all = !t->expand_all; set_toast(t, t->expand_all ? "expanded blocks" : "collapsed blocks"); return;
    case K_CTRL_T: exec_slash_command(t, "/view-plan"); return;
    case K_CTRL_N: exec_slash_command(t, "/new"); return;
    case K_CTRL_R: exec_slash_command(t, "/resume"); return;
    case K_CTRL_BSLASH: exec_slash_command(t, "/dashboard"); return;
    case K_CTRL_P: buf_clear(&t->prompt); prompt_ins(&t->prompt, &t->cursor, "/", 1); t->focus = 0; rebuild_dropdown(t); return;
    case K_STAB: { ModeId cur=t->s->tctx.mode, nxt=next_mode_id(cur); if (!t->s->cfg.plan_mode && nxt==MODE_PLAN) nxt=next_mode_id(nxt); set_cfg(t,"permission_mode",mode_id_name(nxt),false,false,NULL); return; }
    case K_MW_UP: t->scroll_from_bottom += 3; return;
    case K_MW_DN: t->scroll_from_bottom = t->scroll_from_bottom > 3 ? t->scroll_from_bottom - 3 : 0; return;
    case K_PGUP: case K_PGDN: { size_t p = (size_t)(t->chat_y1 - t->chat_y0 + 1); t->scroll_from_bottom = k->code == K_PGUP ? t->scroll_from_bottom + p : (t->scroll_from_bottom > p ? t->scroll_from_bottom - p : 0); return; }
    case K_M_CLICK: if (k->my >= t->chat_y0 && k->my <= t->chat_y1 && t->n_entries) { size_t bh=(size_t)(t->chat_y1-t->chat_y0+1), end=t->total_chat_lines-t->scroll_from_bottom, st=end>bh?end-bh:0; int li=(int)st+(k->my-t->chat_y0); for (size_t i=0;i<t->n_spans;i++) if (li>=t->spans[i].start_line && li<t->spans[i].end_line) { t->sel_entry=t->spans[i].entry_idx; t->focus=1; if (t->spans[i].toggleable) t->entries[t->sel_entry].expanded=!t->entries[t->sel_entry].expanded; break; } } else if (k->my > t->chat_y1) t->focus = 0; return;
    case K_TAB: if (t->focus == 0 && t->n_drop > 0) {
        const DropRow *sel = &t->drop[t->drop_idx];
        char filled[512];
        if (t->drop_kind == DROP_ARG) snprintf(filled, sizeof(filled), "%s %s%s", t->drop_cmd, t->drop_flags, sel->value);
        else snprintf(filled, sizeof(filled), "%s ", sel->left);
        buf_clear(&t->prompt); t->cursor = 0; prompt_ins(&t->prompt, &t->cursor, filled, strlen(filled)); rebuild_dropdown(t); return;
    } t->focus = !t->focus; if (t->focus == 1 && t->sel_entry < 0 && t->n_entries) t->sel_entry = (int)t->n_entries - 1; return;
    }
    if (t->focus == 1) {
        if (k->code == K_UP || (k->code == K_CHAR && k->ch[0] == 'k')) { if (t->sel_entry > 0) t->sel_entry--; else t->scroll_from_bottom++; }
        else if (k->code == K_DOWN || (k->code == K_CHAR && k->ch[0] == 'j')) { if (t->sel_entry + 1 < (int)t->n_entries) t->sel_entry++; else if (t->scroll_from_bottom > 0) t->scroll_from_bottom--; }
        else if ((k->code==K_ENTER||(k->code==K_CHAR&&k->ch[0]=='o')) && t->sel_entry>=0 && (size_t)t->sel_entry<t->n_entries) t->entries[t->sel_entry].expanded = !t->entries[t->sel_entry].expanded;
        else if ((k->code==K_LEFT||(k->code==K_CHAR&&k->ch[0]=='h')) && t->sel_entry>=0 && (size_t)t->sel_entry<t->n_entries) t->entries[t->sel_entry].expanded = false;
        else if ((k->code==K_RIGHT||(k->code==K_CHAR&&k->ch[0]=='l')) && t->sel_entry>=0 && (size_t)t->sel_entry<t->n_entries) t->entries[t->sel_entry].expanded = true;
        else if (k->code == K_ESC) t->focus = 0;
        return;
    }
    if (k->code == K_ESC) { uint64_t now = now_ms(); if (t->prompt.len && now - t->last_esc_ms <= ESC_ESC_MS) { buf_clear(&t->stash); buf_puts(&t->stash, t->prompt.data); buf_clear(&t->prompt); t->cursor = 0; rebuild_dropdown(t); set_toast(t, "stashed draft (Ctrl+S restores)"); } t->last_esc_ms = now; }
    else if (k->code == K_CTRL_S) { if (t->prompt.len) { buf_clear(&t->stash); buf_puts(&t->stash, t->prompt.data); buf_clear(&t->prompt); t->cursor = 0; set_toast(t, "stashed draft"); } else if (t->stash.len) { prompt_ins(&t->prompt, &t->cursor, t->stash.data, t->stash.len); buf_clear(&t->stash); set_toast(t, "restored draft"); } rebuild_dropdown(t); }
    else if (k->code == K_ENTER) {
        if (t->cursor > 0 && t->prompt.data[t->cursor - 1] == '\\') { prompt_del(&t->prompt, t->cursor - 1, t->cursor, &t->cursor); prompt_ins(&t->prompt, &t->cursor, "\n", 1); }
        else if (t->n_drop > 0 && t->drop_kind == DROP_ARG) {
            char cmd_line[512]; snprintf(cmd_line, sizeof(cmd_line), "%s %s%s", t->drop_cmd, t->drop_flags, t->drop[t->drop_idx].value);
            if (t->prompt.data && t->prompt.len) { t->history = (char **)realloc(t->history, (t->n_history + 1) * sizeof(char *)); t->history[t->n_history++] = bs_strdup(t->prompt.data); }
            t->hist_idx = -1; buf_clear(&t->hist_draft); buf_clear(&t->prompt); t->cursor = 0; rebuild_dropdown(t);
            exec_slash_command(t, cmd_line);
        } else if (t->n_drop > 0 && t->drop_kind == DROP_CMD && t->prompt.len && !strchr(t->prompt.data, ' ')) {
            const char *sel = t->drop[t->drop_idx].left;
            if (!strcmp(sel, t->prompt.data)) submit_prompt(t);
            else {
                buf_clear(&t->prompt); t->cursor = 0; prompt_ins(&t->prompt, &t->cursor, sel, strlen(sel));
                if (cmd_has_opts(sel)) prompt_ins(&t->prompt, &t->cursor, " ", 1);
                rebuild_dropdown(t);
            }
        } else submit_prompt(t);
    }
    else if (k->code == K_NEWLINE) { prompt_ins(&t->prompt, &t->cursor, "\n", 1); rebuild_dropdown(t); } else if (k->code == K_CHAR) { prompt_ins(&t->prompt, &t->cursor, k->ch, k->ch_len); rebuild_dropdown(t); }
    else if (k->code == K_BS && t->cursor > 0) { prompt_del(&t->prompt, utf8_prev_b(t->prompt.data, t->cursor), t->cursor, &t->cursor); rebuild_dropdown(t); }
    else if (k->code == K_DEL && t->cursor < t->prompt.len) { prompt_del(&t->prompt, t->cursor, utf8_next_b(t->prompt.data, t->prompt.len, t->cursor), &t->cursor); rebuild_dropdown(t); }
    else if (k->code == K_LEFT && t->cursor > 0) t->cursor = utf8_prev_b(t->prompt.data, t->cursor);
    else if (k->code == K_RIGHT && t->cursor < t->prompt.len) t->cursor = utf8_next_b(t->prompt.data, t->prompt.len, t->cursor);
    else if (k->code == K_HOME || k->code == K_CTRL_A) { while (t->cursor > 0 && t->prompt.data[t->cursor - 1] != '\n') t->cursor--; }
    else if (k->code == K_END) { while (t->cursor < t->prompt.len && t->prompt.data[t->cursor] != '\n') t->cursor++; }
    else if (k->code == K_CTRL_U) { size_t s=t->cursor; while (s>0&&t->prompt.data[s-1]!='\n') s--; if (s==t->cursor&&s>0) s--; prompt_del(&t->prompt,s,t->cursor,&t->cursor); rebuild_dropdown(t); }
    else if (k->code == K_CTRL_K) { size_t e=t->cursor; while (e<t->prompt.len&&t->prompt.data[e]!='\n') e++; prompt_del(&t->prompt,t->cursor,e,&t->cursor); rebuild_dropdown(t); }
    else if (k->code == K_CTRL_W && t->cursor > 0) { size_t c=t->cursor; while (c>0&&isspace((unsigned char)t->prompt.data[c-1])) c--; while (c>0&&!isspace((unsigned char)t->prompt.data[c-1])) c--; prompt_del(&t->prompt,c,t->cursor,&t->cursor); rebuild_dropdown(t); }
    else if (k->code == K_UP) { if (t->n_drop) { if (t->drop_idx > 0) t->drop_idx--; return; } if (!t->n_history) return; if (t->hist_idx < 0) { buf_clear(&t->hist_draft); buf_puts(&t->hist_draft, t->prompt.data?t->prompt.data:""); t->hist_idx = (ssize_t)t->n_history - 1; } else if (t->hist_idx > 0) t->hist_idx--; buf_clear(&t->prompt); buf_puts(&t->prompt, t->history[t->hist_idx]); t->cursor = t->prompt.len; rebuild_dropdown(t); }
    else if (k->code == K_DOWN) { if (t->n_drop) { if (t->drop_idx + 1 < t->n_drop) t->drop_idx++; return; } if (t->hist_idx < 0) return; if ((size_t)t->hist_idx + 1 < t->n_history) { t->hist_idx++; buf_clear(&t->prompt); buf_puts(&t->prompt, t->history[t->hist_idx]); } else { t->hist_idx = -1; buf_clear(&t->prompt); buf_puts(&t->prompt, t->hist_draft.data?t->hist_draft.data:""); } t->cursor = t->prompt.len; rebuild_dropdown(t); }
}

int tui_run(AgentSession *s, const char *initial_prompt, const ImageAttachment *imgs, size_t n_imgs, bool no_alt_screen, bool no_mouse, bool ascii_only) {
    if (!s) return -1;
    TuiState t; memset(&t, 0, sizeof(t)); t.s = s; t.alt_screen = !no_alt_screen; t.mouse_on = !no_mouse; t.ascii_only = ascii_only;
    t.running = true; t.sel_entry = -1; t.hist_idx = -1; t.cancel_ptr = s->tctx.cancel_flag ? s->tctx.cancel_flag : &t.cancel_local; s->tctx.cancel_flag = t.cancel_ptr;
    buf_init(&t.prompt); buf_init(&t.hist_draft); buf_init(&t.stash); buf_init(&t.out_buf); buf_reserve(&t.out_buf, RENDER_BUF_INIT);
    pthread_mutex_init(&t.mu, NULL); pthread_cond_init(&t.app_cv, NULL);
    t.ev_pipe[0] = t.ev_pipe[1] = -1;
    if (pipe(t.ev_pipe) != 0 || pipe(g_win_pipe) != 0) {
        if (t.ev_pipe[0] >= 0) close(t.ev_pipe[0]);
        if (t.ev_pipe[1] >= 0) close(t.ev_pipe[1]);
        if (g_win_pipe[0] >= 0) close(g_win_pipe[0]);
        if (g_win_pipe[1] >= 0) close(g_win_pipe[1]);
        g_win_pipe[0] = g_win_pipe[1] = -1;
        pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
        buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf);
        return -1;
    }
    set_nb(t.ev_pipe[0]); set_nb(t.ev_pipe[1]); set_nb(g_win_pipe[0]); set_nb(g_win_pipe[1]);
    const char *home = getenv("HOME");
    if (home && !strncmp(s->tctx.cwd, home, strlen(home))) snprintf(t.cwd_disp, sizeof(t.cwd_disp), "~%s", s->tctx.cwd + strlen(home)); else snprintf(t.cwd_disp, sizeof(t.cwd_disp), "%s", s->tctx.cwd);
    char gh[PATH_MAX]; join_cwd_path(gh, sizeof(gh), s->tctx.cwd, ".git/HEAD"); Buf gbuf; buf_init(&gbuf);
    if (read_file_buf(gh, 256, &gbuf) == 0 && gbuf.data && !strncmp(gbuf.data, "ref: refs/heads/", 16)) { trim_ascii(gbuf.data + 16); snprintf(t.branch, sizeof(t.branch), "%s", gbuf.data + 16); }
    buf_free(&gbuf); if (s->session_file[0]) session_stream_events(s->session_file, load_entry_cb, &t);
    struct sigaction sa_w={0}, old_w={0}, sa_t={0}, old_t={0}, old_h={0}; sa_w.sa_handler=on_winch; sigaction(SIGWINCH,&sa_w,&old_w); sa_t.sa_handler=on_term_sig; sigaction(SIGTERM,&sa_t,&old_t); sigaction(SIGHUP,&sa_t,&old_h);
    update_winsz(&t); term_enter(&t);
    if (initial_prompt && *initial_prompt) { ImageAttachment *ic = n_imgs && imgs ? (ImageAttachment *)calloc(n_imgs, sizeof(ImageAttachment)) : NULL; for (size_t i = 0; i < n_imgs && ic; i++) { ic[i].path=bs_strdup(imgs[i].path); ic[i].mime=bs_strdup(imgs[i].mime); ic[i].b64=bs_strdup(imgs[i].b64); } start_turn(&t, initial_prompt, ic, n_imgs); }
    unsigned char inbuf[4096]; size_t inlen = 0; bool in_paste = false;
    while (t.running && !g_sig_quit) {
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch && now_ms() >= t.modal.app_hot_exp_ms) { char hc = t.modal.app_hot_ch; t.modal.app_hot_ch = 0; resolve_app_hotkey(&t, hc, now_ms()); }
        render_ui(&t);
        int to_ms = -1;
        if (t.modal.type == MODAL_APPROVAL && t.modal.app_hot_ch) { uint64_t nw = now_ms(), rem = t.modal.app_hot_exp_ms > nw ? t.modal.app_hot_exp_ms - nw : 0; to_ms = (int)(rem > 100 ? 100 : rem); } else if (t.busy) to_ms = 100;
        struct pollfd pfds[3] = {{STDIN_FILENO, POLLIN, 0}, {g_win_pipe[0], POLLIN, 0}, {t.ev_pipe[0], POLLIN, 0}};
        if (poll(pfds, 3, to_ms) < 0 && errno == EINTR) continue;
        if (t.busy) t.tick++;
        if (pfds[1].revents & POLLIN) { char wb[32]; while (read(g_win_pipe[0], wb, sizeof(wb)) > 0) {} update_winsz(&t); }
        if (pfds[2].revents & POLLIN) drain_worker_events(&t);
        if (pfds[0].revents & POLLIN) {
            ssize_t r = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen);
            if (r > 0) {
                inlen += (size_t)r; if (inlen == 1 && inbuf[0] == 0x1b) { struct pollfd sp = {STDIN_FILENO, POLLIN, 0}; if (poll(&sp, 1, 15) > 0) { ssize_t r2 = read(STDIN_FILENO, inbuf + inlen, sizeof(inbuf) - inlen); if (r2 > 0) inlen += (size_t)r2; } }
                size_t pos = 0; KeyEv kev; while (parse_next_key(inbuf, &pos, inlen, &kev, &in_paste)) handle_key(&t, &kev);
                if (pos < inlen) memmove(inbuf, inbuf + pos, inlen - pos);
                inlen -= pos;
            }
        }
    }
    if (t.worker_active) { *t.cancel_ptr = 1; pthread_mutex_lock(&t.mu); t.app_dec = APPROVE_DENY; t.app_resolved = true; pthread_cond_broadcast(&t.app_cv); pthread_mutex_unlock(&t.mu); pthread_join(t.worker, NULL); }
    term_leave(&t); sigaction(SIGWINCH,&old_w,NULL); sigaction(SIGTERM,&old_t,NULL); sigaction(SIGHUP,&old_h,NULL);
    close(t.ev_pipe[0]); close(t.ev_pipe[1]); close(g_win_pipe[0]); close(g_win_pipe[1]); g_win_pipe[0] = g_win_pipe[1] = -1; pthread_mutex_destroy(&t.mu); pthread_cond_destroy(&t.app_cv);
    modal_clear(&t.modal); entries_clear(&t); free(t.entries); free(t.spans); str_list_free(t.history, t.n_history); str_list_free(t.queue, t.n_queue);
    drop_clear(&t); free(t.drop); clear_imgs(&t); buf_free(&t.prompt); buf_free(&t.hist_draft); buf_free(&t.stash); buf_free(&t.out_buf);
    return 0;
}
