#include "bs_agent.h"

/* Default theme: Vantablack (omarchy themes/vantablack/colors.toml).
 * Pure-black surfaces (#000/#090909/#1a1a1a), white foreground (#ffffff),
 * monochrome gray accents derived from the omarchy theme palette. */
const Rgb TUI_PAL[23] = {
    {0,0,0},{9,9,9},{26,26,26},{255,255,255},{236,236,236},{80,80,80},{122,122,122},{92,92,92},{141,141,141},
    {141,141,141},{122,122,122},{176,176,176},{182,182,182},{155,155,155},{185,185,185},{164,164,164},{206,206,206},
    {206,206,206},{236,236,236},{80,80,80},{141,141,141},{58,58,58},{26,26,26}
};

const char *const TUI_LOGO[6] = {
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97 \xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x9d\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x97\xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x96\x88\xe2\x96\x88\xe2\x95\x91",
    "\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x94\xe2\x95\x9d\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x96\x88\xe2\x95\x91",
    "\xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d \xe2\x95\x9a\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x90\xe2\x95\x9d",
};

const char *const TUI_LOGO_ASCII[5] = {
    " ____   ____ ", "| __ ) / ___|", "|  _ \\ \\___ \\", "| |_) | ___) |", "|____/ |____/ "
};

const char *const TUI_SPIN[10] = {
    "\xe2\xa0\x8b","\xe2\xa0\x99","\xe2\xa0\xb9","\xe2\xa0\xb8","\xe2\xa0\xbc",
    "\xe2\xa0\xb4","\xe2\xa0\xa6","\xe2\xa0\xa7","\xe2\xa0\x87","\xe2\xa0\x8f"
};

const TuiCmdDef TUI_COMMANDS[] = {
    {"/help","commands & keys",false},{"/changelog","version changelog",false},{"/plan","plan mode; /plan <task>",false},{"/ask","ask mode (y/a/n)",false},{"/auto","toggle auto mode",false},{"/dont-ask","decline approvals",false},
    {"/always-approve","toggle always-approve",false},{"/model","choose model (--session)",true},{"/provider","switch provider",true},{"/harness","switch or pin harness",true},{"/lora","per-harness LoRA adapter",true},{"/reasoning","where reasoning shows up",true},{"/mode","pick/set mode",true},{"/effort","reasoning effort (--session)",true},{"/variant","nitro|floor|exacto|off",true},
    {"/fallback","fallback models",true},{"/subagents","subagent model",true},{"/subagent-view","open subagent viewer",false},{"/subagent-effort","subagent effort",true},{"/max-agents","max agents: <n>|total <n>|off",true},{"/max-total-agents","global bscode agent limit",true},{"/remote","execution host",true},{"/resume","resume session",false},{"/new","new session",false},
    {"/compact","summarize context",false},{"/context","context & sandbox",false},{"/copy","copy answer: [N] [file]",false},{"/export","export markdown",false},{"/history","prompt history",false},{"/recap","session recap",false},
    {"/rename","rename session",false},{"/delete","delete session",false},{"/session-info","session details",false},{"/usage","token usage",false},{"/view-plan","show plan",false},{"/settings","view settings",false},
    {"/login","set API key",false},{"/logout","remove API key",false},{"/mcps","MCP servers",false},{"/peers","remote peers",false},{"/sync","sync peer sessions",true},{"/doctor","health checks",false},
    {"/release-notes","changelog",false},{"/image","attach image or PDF",true},{"/pdf","attach PDF",true},{"/attach","attach image or PDF",true},{"/skills","loaded skills",false},{"/transcript","full transcript",false},{"/find","search chat",false},{"/queue","queued prompts",false},{"/bg","background jobs",false},
    {"/privacy","privacy info",false},{"/docs","bundled docs",true},{"/tutorial","quick tips",false},{"/shortcuts","keys & mouse",false},{"/dashboard","session dashboard",false},{"/fullscreen","fullscreen list",false},
    {"/minimal","short list",false},{"/rewind","fresh chat, keep log",false},{"/mouse","toggle mouse",true},{"/quit","exit",false},
};
const size_t TUI_N_COMMANDS = sizeof(TUI_COMMANDS) / sizeof(TUI_COMMANDS[0]);

const TuiKeyDef TUI_KEYMAP[] = {
    {"Enter","send/queue prompt"},{"Shift+Enter/Ctrl+J","newline"},{"Up/Down","cursor row/history"},{"Left/Right","move cursor"},
    {"Opt+Left/Right","word move"},{"Opt+Backspace","delete word"},{"Ctrl+A/U/K/W","line/word edit"},{"Ctrl+E","toggle thinking"},
    {"Ctrl+B","background cmd / left"},{"Ctrl+V / Super+V","paste image or text"},{"Ctrl+O","fold/unfold blocks"},
    {"Tab","focus or complete"},{"Ctrl+C","clear/stop/quit(2x)"},{"Ctrl+X","stop turn/shortcuts"},{"Esc","close; 2x stash"},
    {"Shift+Tab","cycle mode"},{"Ctrl+P","command palette"},{"F1 / Ctrl+.","shortcuts"},{"F2","settings"},
    {"F3 / Ctrl+\\","dashboard"},{"Ctrl+T/N/R","plan/new/resume"},{"Ctrl+G","open subagent"},{"Ctrl+S","stash/restore"},{"Ctrl+D/Q","del/quit"},
    {"Shift+Arrows","select prompt text"},{"Mouse","drag to copy / click"},
};
const size_t TUI_N_KEYMAP = sizeof(TUI_KEYMAP) / sizeof(TUI_KEYMAP[0]);

void tui_join_cwd(char *out, size_t cap, const char *cwd, const char *rel) {
    if (!out || !cap) return;
    if (!rel) rel = "";
    if (rel[0] == '/' || !cwd || !*cwd) { snprintf(out, cap, "%s", rel); return; }
    size_t cl = strlen(cwd);
    if (cl + 2 >= cap) { snprintf(out, cap, "%.*s", (int)(cap - 1), cwd); return; }
    memcpy(out, cwd, cl);
    out[cl] = '/';
    snprintf(out + cl + 1, cap - cl - 1, "%s", rel);
}

size_t tui_utf8_prev(const char *s, size_t i) {
    size_t j = i ? i - 1 : 0;
    while (j > 0 && ((unsigned char)s[j] & 0xC0) == 0x80) j--;
    return j;
}

void tui_append_cell_safe(Buf *b, const char *s, size_t len) {
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\x1b') {
            i++;
            if (i < len && s[i] == '[') {
                for (i++; i < len && !((unsigned char)s[i] >= '@' && (unsigned char)s[i] <= '~'); i++) {}
                if (i < len) i++;
            } else if (i < len && s[i] == ']') {
                for (i++; i < len; i++) {
                    if (s[i] == '\x07') { i++; break; }
                    if (s[i] == '\x1b' && i + 1 < len && s[i + 1] == '\\') { i += 2; break; }
                }
            }
        } else if (c == '\t') { buf_puts(b, "  "); i++; }
        else if (c < 0x20 && c != '\n') i++;
        else { size_t nx = tui_utf8_next(s, len, i); buf_push(b, s + i, nx - i); i = nx; }
    }
}

void tui_fmt_dur(uint64_t ms, char *o, size_t c) {
    double s = (double)ms / 1000.0;
    if (s < 10.0) snprintf(o, c, "%.1fs", floor(s * 10.0) / 10.0);
    else if (s < 60.0) snprintf(o, c, "%llus", (unsigned long long)floor(s));
    else { unsigned long long m = (unsigned long long)floor(s / 60.0); snprintf(o, c, "%llum%llus", m, (unsigned long long)floor(fmod(s, 60.0))); }
}

void tui_fmt_tok(uint64_t n, char *o, size_t c) {
    if (n < 1000) snprintf(o, c, "%llu", (unsigned long long)n);
    else if (n < 1000000) snprintf(o, c, "%lluK", (unsigned long long)((n + 500) / 1000));
    else snprintf(o, c, "%.1fM", (double)n / 1e6);
}

int tui_mode_ci(const char *m) {
    if (!m) return C_FG_DARK;
    return !strcmp(m,"plan")?C_PLAN:!strcmp(m,"ask")?C_BLUE:!strcmp(m,"auto")?C_GREEN:!strcmp(m,"always-approve")?C_RED:!strcmp(m,"dont-ask")?C_YELLOW:C_FG_DARK;
}

void tui_b_spaces(Buf *b, int n) { while (n-- > 0) buf_push_c(b, ' '); }

void tui_b_clip_n(Buf *b, const char *s, size_t len, int mc, int *uc) {
    if (!s || mc <= 0) return;
    size_t i = 0; int u = 0;
    while (i < len && u < mc) {
        if (s[i] == '\n' || s[i] == '\r') { i++; continue; }
        size_t nx = tui_utf8_next(s, len, i);
        buf_push(b, s + i, nx - i); u++; i = nx;
    }
    if (uc) *uc += u;
}
void tui_b_clip(Buf *b, const char *s, int mc, int *uc) { if (s) tui_b_clip_n(b, s, strlen(s), mc, uc); }
void tui_b_clip_oneline(Buf *b, const char *s, size_t len, int max_cols) {
    if (!b || !s || max_cols <= 0) return;
    int u = 0;
    for (size_t i = 0; i < len && u < max_cols; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r' || c == '\t') { if (u > 0 && b->data[b->len - 1] != ' ') { buf_push_c(b, ' '); u++; } i++; }
        else if (c < 0x20) i++;
        else { size_t nx = tui_utf8_next(s, len, i); buf_push(b, s + i, nx - i); u++; i = nx; }
    }
}
void tui_sanitize_oneline(const char *s, size_t len, Buf *out, int max_cols) { tui_b_clip_oneline(out, s, len, max_cols); }
void tui_append_trunc(Buf *dst, const char *s, size_t len) {
    if (!dst || !s) return;
    if (len > MAX_TOOL_OUTPUT) { tui_append_cell_safe(dst, s, MAX_TOOL_OUTPUT); buf_printf(dst, "\n... [truncated %zu bytes]", len - MAX_TOOL_OUTPUT); }
    else tui_append_cell_safe(dst, s, len);
}

void tui_b_line(Buf *b, int r, int c, int fg, bool bd, const char *s, int mc) {
    tui_b_mv(b, r, c); tui_b_fg(b, fg);
    if (bd) buf_puts(b, "\x1b[1m");
    tui_b_clip(b, s, mc, NULL); tui_b_rst(b);
}

void tui_b_row_hl(Buf *b, int r, int x, int w, int bg) {
    if (w <= 0) return;
    tui_b_mv(b, r, x); tui_b_bg(b, bg); tui_b_spaces(b, w); tui_b_rst(b);
}

void tui_entries_clear(TuiState *t) {
    for (size_t i = 0; i < t->n_entries; i++) {
        buf_free(&t->entries[i].text);
        md_lines_free(&t->entries[i].cached_md);
    }
    t->n_entries = 0; t->drag_kind = 0; t->csel_active = false;
    tui_subagents_clear(t);
}

Entry *tui_push_entry(TuiState *t, EntryKind k) {
    if (t->n_entries >= MAX_ENTRIES) {
        buf_free(&t->entries[0].text);
        md_lines_free(&t->entries[0].cached_md);
        memmove(&t->entries[0], &t->entries[1], (--t->n_entries) * sizeof(Entry));
    }
    if (t->n_entries == t->cap_entries) {
        t->cap_entries = t->cap_entries ? t->cap_entries * 2 : 64;
        t->entries = (Entry *)realloc(t->entries, t->cap_entries * sizeof(Entry));
    }
    Entry *e = &t->entries[t->n_entries++];
    memset(e, 0, sizeof(*e)); e->kind = k; e->subagent_idx = -1; buf_init(&e->text);
    return e;
}

void tui_format_tool_summary(const char *args_json, char *out, size_t cap) {
    if (!out || !cap) return;
    out[0] = '\0';
    if (!args_json || !*args_json) return;
    Arena a; arena_init(&a, 1024);
    Json *j = json_parse(&a, args_json, strlen(args_json), NULL, 0);
    const char *val = NULL;
    if (j && j->kind == J_OBJ) {
        static const char *const keys[] = {
            "path", "file_path", "pattern", "command", "query", "url", "name", "prompt", "task", "code"
        };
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
    while (*src && (unsigned char)*src <= 0x20) src++;
    Buf clean; buf_init(&clean);
    tui_sanitize_oneline(src, strlen(src), &clean, 61);
    const char *s = clean.data ? clean.data : "";
    size_t sl = strlen(s);
    if (tui_utf8_cols(s, sl) > 60) {
        size_t end = 0;
        for (size_t c = 0; c < 57 && end < sl; c++) end = tui_utf8_next(s, sl, end);
        snprintf(out, cap, "%.*s...", (int)end, s);
    } else snprintf(out, cap, "%s", s);
    buf_free(&clean); arena_free(&a);
}

void tui_reset_hitboxes(TuiState *t) {
    memset(&t->chat_y0, 0, offsetof(TuiState, hb_end_) - offsetof(TuiState, chat_y0));
}

void tui_add_notice(TuiState *t, const char *msg, int lvl) { Entry *e = tui_push_entry(t, ENT_NOTICE); e->level = lvl; if (msg) tui_append_cell_safe(&e->text, msg, strlen(msg)); }
void tui_set_toast(TuiState *t, const char *msg) { snprintf(t->toast, sizeof(t->toast), "%s", msg ? msg : ""); t->toast_until_ms = now_ms() + 3000; }
void tui_queue_push(TuiState *t, const char *s) {
    if (!t || !s || bs_str_is_blank(s, strlen(s))) return;
    char **nq = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *));
    if (!nq) return;
    t->queue = nq; t->queue[t->n_queue++] = bs_strdup(s); tui_queue_persist(t);
}

void tui_queue_insert(TuiState *t, size_t idx, const char *s) {
    if (!t || !s || bs_str_is_blank(s, strlen(s))) return;
    if (idx > t->n_queue) idx = t->n_queue;
    char **nq = (char **)realloc(t->queue, (t->n_queue + 1) * sizeof(char *));
    if (!nq) return;
    t->queue = nq;
    if (idx < t->n_queue) memmove(&t->queue[idx + 1], &t->queue[idx], (t->n_queue - idx) * sizeof(char *));
    t->queue[idx] = bs_strdup(s); t->n_queue++;
    if (t->editing_queue_idx >= (int64_t)idx) t->editing_queue_idx++;
    if (t->send_on_idle >= (int64_t)idx) t->send_on_idle++;
    tui_queue_persist(t);
}

char *tui_queue_take(TuiState *t, size_t idx) {
    if (!t || idx >= t->n_queue) return NULL;
    char *item = t->queue[idx];
    if (idx + 1 < t->n_queue) memmove(&t->queue[idx], &t->queue[idx + 1], (t->n_queue - idx - 1) * sizeof(char *));
    if (--t->n_queue == 0) { free(t->queue); t->queue = NULL; }
    if (t->editing_queue_idx >= 0) { if ((int64_t)idx < t->editing_queue_idx) t->editing_queue_idx--; if (t->editing_queue_idx > (int64_t)t->n_queue) t->editing_queue_idx = (int64_t)t->n_queue; }
    if (t->send_on_idle >= 0) { if ((int64_t)idx == t->send_on_idle) t->send_on_idle = -1; else if ((int64_t)idx < t->send_on_idle) t->send_on_idle--; }
    tui_queue_persist(t); return item;
}

void tui_queue_remove(TuiState *t, size_t idx) { free(tui_queue_take(t, idx)); }

void tui_clear_imgs(TuiState *t) {
    for (size_t i = 0; i < t->n_pending_imgs; i++) image_attachment_free(&t->pending_imgs[i]);
    free(t->pending_imgs); t->pending_imgs = NULL; t->n_pending_imgs = 0;
}

void tui_tildify_path(const char *path, char *out, size_t cap) {
    if (!out || !cap) return;
    if (!path || !*path) { out[0] = '\0'; return; }
    const char *home = getenv("HOME");
    size_t hl = home ? strlen(home) : 0;
    if (home && hl > 0 && !strncmp(path, home, hl) && (path[hl] == '\0' || path[hl] == '/'))
        snprintf(out, cap, "~%s", path + hl);
    else
        snprintf(out, cap, "%s", path);
}

void tui_refresh_git_branch(TuiState *t) {
    t->branch[0] = '\0';
    char gh[PATH_MAX];
    tui_join_cwd(gh, sizeof(gh), t->s->tctx.cwd, ".git/HEAD");
    Buf gbuf; buf_init(&gbuf);
    if (read_file_buf(gh, 256, &gbuf) == 0 && gbuf.data && !strncmp(gbuf.data, "ref: refs/heads/", 16)) {
        trim_ascii(gbuf.data + 16);
        snprintf(t->branch, sizeof(t->branch), "%s", gbuf.data + 16);
    }
    buf_free(&gbuf);
}

void tui_format_model_label(const BsConfig *cfg, const char *prov, const char *mod, const char *var, char *out, size_t cap) {
    if (!out || !cap) return;
    char wired[192];
    display_model_id(cfg, prov, mod, var, wired, sizeof(wired));
    if (is_localhost_provider(cfg, prov)) snprintf(out, cap, "%s", wired);
    else snprintf(out, cap, "%s:%s", prov ? prov : "", wired);
}

void tui_count_attach_kinds(const ImageAttachment *imgs, size_t n, size_t *oi, size_t *op) {
    size_t ni = 0, np = 0;
    for (size_t i = 0; i < n; i++) {
        if (imgs[i].mime && !strcmp(imgs[i].mime, "application/pdf")) np++;
        else ni++;
    }
    *oi = ni; *op = np;
}

const char *tui_format_attach_noun(size_t ni, size_t np, bool for_turn, char *out, size_t cap) {
    if (np > 0 && ni == 0) {
        if (np == 1) snprintf(out, cap, "%sPDF", for_turn ? "attached " : "");
        else snprintf(out, cap, "%zu %sPDFs", np, for_turn ? "attached " : "");
    } else if (ni > 0 && np == 0) {
        if (ni == 1) snprintf(out, cap, "%simage", for_turn ? "attached " : "");
        else snprintf(out, cap, "%zu %simages", ni, for_turn ? "attached " : "");
    } else {
        snprintf(out, cap, "%zu image%s, %zu PDF%s", ni, ni == 1 ? "" : "s", np, np == 1 ? "" : "s");
    }
    return out;
}

void tui_modal_clear(Modal *m) {
    for (size_t i = 0; i < m->n_items; i++) { free(m->items[i].label); free(m->items[i].value); free(m->items[i].hint); }
    free(m->items);
    for (size_t i = 0; i < m->n_tlines; i++) free(m->tlines[i]);
    free(m->tlines); buf_free(&m->input); memset(m, 0, sizeof(*m)); buf_init(&m->input);
}

void tui_modal_add_item(Modal *m, const char *lbl, const char *val, const char *hint, bool grp) {
    if (m->n_items == m->cap_items) {
        m->cap_items = m->cap_items ? m->cap_items * 2 : 16;
        m->items = (PickItem *)realloc(m->items, m->cap_items * sizeof(PickItem));
    }
    m->items[m->n_items++] = (PickItem){bs_strdup(lbl), bs_strdup(val), bs_strdup(hint ? hint : ""), grp};
}

void tui_open_text_modal(TuiState *t, const char *title, const char *text) {
    tui_modal_clear(&t->modal); t->modal.type = MODAL_TEXT;
    snprintf(t->modal.title, sizeof(t->modal.title), "%s", title ? title : "");
    size_t cap = 0;
    for (const char *p = text ? text : ""; *p; ) {
        const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
        Buf tmp; buf_init(&tmp); tui_append_cell_safe(&tmp, p, len);
        if (t->modal.n_tlines == cap) { cap = cap ? cap * 2 : 32; t->modal.tlines = (char **)realloc(t->modal.tlines, cap * sizeof(char *)); }
        t->modal.tlines[t->modal.n_tlines++] = buf_take(&tmp, NULL);
        p = nl ? nl + 1 : p + len;
    }
    if (!t->modal.n_tlines) { t->modal.tlines = (char **)malloc(sizeof(char *)); t->modal.tlines[0] = bs_strdup(""); t->modal.n_tlines = 1; }
}
void tui_open_picker(TuiState *t, ModalAct act, const char *title, const char *body, bool dash) {
    tui_modal_clear(&t->modal); t->modal.type = MODAL_PICKER; t->modal.act = act; t->modal.dashboard = dash;
    snprintf(t->modal.title, sizeof(t->modal.title), "%s", title ? title : "");
    if (body) snprintf(t->modal.body, sizeof(t->modal.body), "%s", body);
}
void tui_open_yesno(TuiState *t, ModalAct act, const char *title, const char *body, const char *nl, const char *nv, const char *yl, const char *yv) {
    tui_open_picker(t, act, title, body, false); tui_modal_add_item(&t->modal, nl, nv, "", false); tui_modal_add_item(&t->modal, yl, yv, "", false);
}
void tui_open_input_modal(TuiState *t, ModalAct act, const char *title, const char *body, const char *hint, bool secret, const char *arg) {
    tui_modal_clear(&t->modal); t->modal.type = MODAL_INPUT; t->modal.act = act; t->modal.secret = secret;
    snprintf(t->modal.title, sizeof(t->modal.title), "%s", title ? title : "");
    if (body) snprintf(t->modal.body, sizeof(t->modal.body), "%s", body);
    if (hint) snprintf(t->modal.hint, sizeof(t->modal.hint), "%s", hint);
    if (arg) snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", arg);
}

void tui_resolve_app_hotkey(TuiState *t, char hc, uint64_t now) {
    Modal *m = &t->modal;
    if (m->app_confirm_always) {
        m->app_confirm_always = false;
        if (hc == 'y') tui_apply_approval(t, APPROVE_ALWAYS);
    } else if (hc == 'y') tui_apply_approval(t, APPROVE_ONCE);
    else if (hc == 'n') tui_apply_approval(t, APPROVE_DENY);
    else if (hc == 'a' && m->app_remember) {
        m->app_confirm_always = true; m->app_yes_sel = false; m->app_from_key = true;
        m->app_armed_ms = now + DIALOG_ARM_MS;
    }
}

static void app_type_char(TuiState *t, char ch) {
    t->modal.app_typed = true; t->psel_anchor = -1;
    snprintf(t->modal.app_note, sizeof(t->modal.app_note), "typing goes to the input box");
    tui_prompt_ins(&t->prompt, &t->cursor, &ch, 1);
}

static void handle_approval_key(TuiState *t, const KeyEv *k, uint64_t now) {
    Modal *m = &t->modal;
    uint64_t win = t->s->cfg.approval_key_window_ms > 5000 ? 5000 : t->s->cfg.approval_key_window_ms;
    if (k->code == K_ESC) {
        if (m->app_confirm_always) { m->app_confirm_always = false; m->app_hot_ch = 0; }
        else tui_apply_approval(t, APPROVE_DENY);
    } else if (k->code == K_UP || k->code == K_DOWN) {
        m->app_typed = false; m->app_note[0] = '\0';
        if (m->app_confirm_always) m->app_yes_sel = !m->app_yes_sel;
        else { int n = m->app_remember ? 3 : 2; m->app_sel = (k->code == K_UP) ? (m->app_sel + n - 1) % n : (m->app_sel + 1) % n; }
    } else if (k->code == K_ENTER) {
        if (m->app_hot_ch) { char hc = m->app_hot_ch; m->app_hot_ch = 0; tui_resolve_app_hotkey(t, hc, now); }
        else if (m->app_confirm_always) { if (now >= m->app_armed_ms) { bool y = m->app_yes_sel; m->app_confirm_always = false; if (y) tui_apply_approval(t, APPROVE_ALWAYS); } }
        else if (!m->app_typed && !t->prompt.len) {
            ApprovalDecision d = m->app_remember ? (m->app_sel == 0 ? APPROVE_ONCE : m->app_sel == 1 ? APPROVE_ALWAYS : APPROVE_DENY) : (m->app_sel == 0 ? APPROVE_ONCE : APPROVE_DENY);
            if (d == APPROVE_ALWAYS) { m->app_confirm_always = true; m->app_yes_sel = false; m->app_from_key = false; m->app_armed_ms = now + DIALOG_ARM_MS; }
            else tui_apply_approval(t, d);
        } else if (t->prompt.len) { bool ok = !bs_str_is_blank(t->prompt.data, t->prompt.len); if (ok) tui_queue_push(t, t->prompt.data); buf_clear(&t->prompt); t->cursor = 0; t->psel_anchor = -1; if (ok) tui_set_toast(t, "queued prompt"); }
    } else if (k->code == K_CHAR && k->ch_len == 1) {
        char ch = k->ch[0];
        if (m->app_hot_ch) {
            char pr = m->app_hot_ch; m->app_hot_ch = 0;
            if (m->app_confirm_always && m->app_from_key) { app_type_char(t, 'a'); m->app_confirm_always = false; }
            app_type_char(t, pr); app_type_char(t, ch);
        } else if (m->app_confirm_always) {
            if (now >= m->app_armed_ms && (ch == 'y' || ch == 'n')) {
                if (!win) { m->app_confirm_always = false; if (ch == 'y') tui_apply_approval(t, APPROVE_ALWAYS); }
                else { m->app_hot_ch = ch; m->app_hot_exp_ms = now + win; snprintf(m->app_note, sizeof(m->app_note), ch == 'y' ? "y: allow always..." : "n: back..."); }
            } else { bool fk = m->app_from_key; m->app_confirm_always = false; if (fk) app_type_char(t, 'a'); app_type_char(t, ch); }
        } else if (!m->app_typed && !t->prompt.len && now >= m->app_armed_ms && (ch == 'y' || ch == 'n' || (ch == 'a' && m->app_remember))) {
            if (!win) tui_resolve_app_hotkey(t, ch, now);
            else { m->app_hot_ch = ch; m->app_hot_exp_ms = now + win; snprintf(m->app_note, sizeof(m->app_note), ch == 'y' ? "y: allow once..." : ch == 'a' ? "a: allow always?..." : "n: deny..."); }
        } else app_type_char(t, ch);
    } else if (k->code == K_BS && t->cursor > 0) { t->psel_anchor = -1; tui_prompt_del(&t->prompt, tui_utf8_prev(t->prompt.data, t->cursor), t->cursor, &t->cursor); }
}

static bool modal_edit_input_key(Modal *m, const KeyEv *k) {
    if (k->code == K_BS && m->input.len > 0) m->input.len = tui_utf8_prev(m->input.data, m->input.len);
    else if ((k->code == K_WORD_BS || k->code == K_CTRL_W) && m->input.len > 0) m->input.len = tui_word_left_pos(m->input.data, m->input.len);
    else if (k->code == K_CTRL_U) m->input.len = 0;
    else if (k->code == K_CHAR) { buf_push(&m->input, k->ch, k->ch_len); return true; }
    else return (k->code == K_BS || k->code == K_WORD_BS || k->code == K_CTRL_W);
    if (m->input.data) m->input.data[m->input.len] = '\0';
    return true;
}

static bool dash_prompt_is_cmd(const char *s) {
    if (!s) return false;
    while (*s && isspace((unsigned char)*s)) s++;
    if (*s == '!' || !strcmp(s, "-m") || !strncmp(s, "-m ", 3) || !strncmp(s, "-m\t", 3)) return true;
    if (*s == '/') { const char *sp = strpbrk(s, " \t\n"); size_t tl = sp ? (size_t)(sp - s) : strlen(s); return tl > 1 && !memchr(s + 1, '/', tl - 1); }
    return false;
}

static void handle_picker_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    size_t sfilt[256], *filt = m->n_items > 256 ? (size_t *)malloc(m->n_items * sizeof(size_t)) : sfilt;
    size_t nf = (m->n_items && filt) ? tui_picker_filtered_indices(m, filt, m->n_items) : 0;
    if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
    bool dash_p = m->dashboard && !m->filter_focus, filt_edit = m->searchable && (!m->dashboard || m->filter_focus);
    if (m->dashboard && k->code == K_CTRL_F) m->filter_focus = !m->filter_focus;
    else if (m->dashboard && m->filter_focus && k->code == K_TAB) m->filter_focus = false;
    else if (k->code == K_ESC) {
        if (m->searchable && m->input.len > 0) { buf_clear(&m->input); m->pick_idx = 0; }
        else if (m->dashboard && m->filter_focus) m->filter_focus = false;
        else tui_modal_clear(m);
    } else if (filt_edit && modal_edit_input_key(m, k)) m->pick_idx = 0;
    else if ((k->code == K_UP || k->code == K_MW_UP) && m->pick_idx > 0) { m->pick_idx--; if (dash_p && t->prompt.len > 0) m->filter_focus = true; }
    else if ((k->code == K_DOWN || k->code == K_MW_DN) && m->pick_idx + 1 < nf) { m->pick_idx++; if (dash_p && t->prompt.len > 0) m->filter_focus = true; }
    else if (k->code == K_PGUP) { m->pick_idx = m->pick_idx > 8 ? m->pick_idx - 8 : 0; if (dash_p && t->prompt.len > 0) m->filter_focus = true; }
    else if (k->code == K_PGDN && nf) { m->pick_idx = m->pick_idx + 8 < nf ? m->pick_idx + 8 : nf - 1; if (dash_p && t->prompt.len > 0) m->filter_focus = true; }
    else if (k->code == K_HOME) m->pick_idx = 0;
    else if (k->code == K_END && nf) m->pick_idx = nf - 1;
    else if (k->code == K_ENTER && dash_p && (!bs_str_is_blank(t->prompt.data, t->prompt.len) || t->n_pending_imgs > 0)) {
        bool is_cmd = dash_prompt_is_cmd(t->prompt.data);
        tui_modal_clear(m);
        if (!is_cmd && !tui_park_and_new_session(t, NULL)) { if (filt != sfilt) free(filt); return; }
        tui_submit_prompt(t);
    } else if (k->code == K_ENTER && (nf > 0 || (m->searchable && (m->act == ACT_MODEL || m->act == ACT_LORA) && m->input.len > 0))) {
        char *val = (nf > 0) ? bs_strdup(m->items[filt[m->pick_idx]].value) : bs_strdup(m->input.data);
        char act_arg[160]; snprintf(act_arg, sizeof(act_arg), "%s", m->act_arg);
        ModalAct act = m->act; tui_modal_clear(m);
        tui_exec_picker_selection(t, act, act_arg, val);
        free(val);
    }
    if (filt != sfilt) free(filt);
}

static void handle_input_modal_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    if (k->code == K_ESC) { tui_modal_clear(m); return; }
    if (k->code != K_ENTER) { modal_edit_input_key(m, k); return; }
    char *val = bs_strdup(m->input.data ? m->input.data : "");
    trim_ascii(val);
    ModalAct act = m->act; char arg[160]; snprintf(arg, sizeof(arg), "%s", m->act_arg);
    if (!*val) { snprintf(m->err, sizeof(m->err), "value cannot be empty"); free(val); return; }
    if (act == ACT_MAX_AGENTS || act == ACT_MAX_TOTAL_AGENTS) {
        const char *nv = (!strcasecmp(val, "off") || !strcasecmp(val, "default") || !strcasecmp(val, "none")) ? "0" : val;
        bool ok_num = (*nv != '\0');
        for (size_t i = 0; nv[i]; i++) if (!isdigit((unsigned char)nv[i])) { ok_num = false; break; }
        if (!ok_num) { snprintf(m->err, sizeof(m->err), "enter a non-negative integer or off"); free(val); return; }
        tui_modal_clear(m); tui_set_cfg(t, act == ACT_MAX_TOTAL_AGENTS ? "max_total_agents" : "max_agents", nv, true, false, NULL);
    } else {
        tui_modal_clear(m);
        if (act == ACT_LOGIN) tui_add_notice(t, save_api_key(arg, val) == 0 ? "API key saved" : "save failed", 0);
        else if (act == ACT_RENAME) tui_add_notice(t, session_rename(arg, val) == 0 ? "session renamed" : "rename failed", 0);
        else if (act == ACT_MODEL_CUSTOM) tui_set_cfg(t, "default_model", val, strcmp(arg, "session") != 0, false, NULL);
        else if (act == ACT_REMOTE_CUSTOM) tui_set_cfg(t, "remote_host", (!strcasecmp(val, "local") || !strcasecmp(val, "off") || !strcasecmp(val, "none")) ? "" : val, true, false, NULL);
    }
    free(val);
}

void tui_handle_modal_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    if (m->type == MODAL_APPROVAL) handle_approval_key(t, k, now_ms());
    else if (m->type == MODAL_TEXT) {
        size_t st = (size_t)(t->rows > 10 ? t->rows - 6 : 4);
        if (k->code == K_ESC || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'q')) tui_modal_clear(m);
        else if ((k->code == K_UP || k->code == K_MW_UP || (k->code == K_CHAR && k->ch[0] == 'k')) && m->text_off > 0) m->text_off--;
        else if (k->code == K_DOWN || k->code == K_MW_DN || (k->code == K_CHAR && k->ch[0] == 'j')) m->text_off++;
        else if (k->code == K_PGUP || k->code == K_CTRL_U) m->text_off = m->text_off > st ? m->text_off - st : 0;
        else if (k->code == K_PGDN || k->code == K_CTRL_D) m->text_off += st;
    } else if (m->type == MODAL_PICKER) handle_picker_key(t, k);
    else if (m->type == MODAL_INPUT) handle_input_modal_key(t, k);
    else if (m->type == MODAL_SUBAGENT) tui_subagent_handle_key(t, k);
}
