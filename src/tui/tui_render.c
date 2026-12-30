#include "bs_agent.h"

static int valid_ci(int ci, int fb) { return (ci >= 0 && ci < 23) ? ci : fb; }

static void apply_span_style(Buf *b, const MdSpan *sp, bool has_lbg, int lbg) {
    tui_b_rst(b);
    if (sp->has_bg) tui_b_bg(b, valid_ci(sp->bg, C_BG)); else if (has_lbg) tui_b_bg(b, lbg);
    tui_b_fg(b, valid_ci(sp->fg, C_FG));
    if (sp->bold) { buf_puts(b, "\x1b[1m"); } if (sp->italic) { buf_puts(b, "\x1b[3m"); }
    if (sp->underline) { buf_puts(b, "\x1b[4m"); } if (sp->strike) { buf_puts(b, "\x1b[9m"); }
}

void tui_render_md_line_sel(Buf *b, int row, int x0, int max_cols, const MdLine *rl, int sel_c0, int sel_c1) {
    if (max_cols <= 0) return;
    tui_b_mv(b, row, x0);
    int used = 0, lbg = rl->has_line_bg ? valid_ci(rl->line_bg, C_BG) : C_BG;
    bool has_sel = (sel_c0 >= 0 && sel_c1 >= sel_c0);
    for (size_t si = 0; si < rl->n_spans && used < max_cols; si++) {
        const MdSpan *sp = &rl->spans[si];
        apply_span_style(b, sp, rl->has_line_bg, lbg);
        if (!has_sel) { tui_b_clip_n(b, sp->text, sp->len, max_cols - used, &used); continue; }
        bool in_sel = false;
        for (size_t i = 0; i < sp->len && used < max_cols; ) {
            if (sp->text[i] == '\n' || sp->text[i] == '\r') { i++; continue; }
            size_t nx = tui_utf8_next(sp->text, sp->len, i);
            bool want_sel = (used >= sel_c0 && used <= sel_c1);
            if (want_sel != in_sel) {
                if (want_sel) { tui_b_rst(b); tui_b_bg(b, C_BLUE); tui_b_fg(b, C_BG); }
                else apply_span_style(b, sp, rl->has_line_bg, lbg);
                in_sel = want_sel;
            }
            buf_push(b, sp->text + i, nx - i); used++; i = nx;
        }
    }
    if (rl->has_line_bg && used < max_cols) { tui_b_rst(b); tui_b_bg(b, lbg); tui_b_spaces(b, max_cols - used); }
    tui_b_rst(b);
}
void tui_render_md_line(Buf *b, int row, int x0, int max_cols, const MdLine *rl) { tui_render_md_line_sel(b, row, x0, max_cols, rl, -1, -1); }

void tui_draw_box_titled(Buf *b, int x, int y, int w, int h, int bd, int bg, const char *title, int tfg) {
    if (w < 2 || h < 2) return;
    bool has_t = (title && *title && w > 5);
    for (int r = 0; r < h; r++) {
        tui_b_mv(b, y + r, x);
        if (bg < 0) tui_b_rst(b); else tui_b_bg(b, bg);
        tui_b_fg(b, bd);
        if (r == 0) {
            buf_puts(b, "\xe2\x95\xad");
            if (has_t) {
                int tw = 0; buf_puts(b, "\xe2\x94\x80"); tui_b_fg(b, tfg); buf_puts(b, "\x1b[1m");
                tui_b_clip(b, title, w - 4, &tw); tui_b_rst(b); if (bg >= 0) tui_b_bg(b, bg); tui_b_fg(b, bd);
                for (int c = 2 + tw; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            } else for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            buf_puts(b, "\xe2\x95\xae");
        } else if (r == h - 1) {
            buf_puts(b, "\xe2\x95\xb0"); for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80"); buf_puts(b, "\xe2\x95\xaf");
        } else { buf_puts(b, "\xe2\x94\x82"); tui_b_spaces(b, w - 2); buf_puts(b, "\xe2\x94\x82"); }
        tui_b_rst(b);
    }
}
static void draw_box(Buf *b, int x, int y, int w, int h, int bd, int bg) { tui_draw_box_titled(b, x, y, w, h, bd, bg, NULL, C_TEAL); }
int tui_fmt_spec_stats(uint64_t acc, uint64_t prop, char *buf, size_t cap) { if (!prop || !buf || !cap) return 0; return snprintf(buf, cap, "%.0f%% (%llu/%llu)", (double)acc * 100.0 / (double)prop, (unsigned long long)acc, (unsigned long long)prop) > 0; }
static void render_status_bar(TuiState *t, Buf *b) {
    AgentSession *s = t->s; const char *mode = mode_id_name(s->tctx.mode);
    char target[260], badge[32], via[80] = "", mpill[32], ub[24], cb[24];
    tui_format_model_label(&s->cfg, s->provider, s->effective_model[0] ? s->effective_model : s->model, s->variant, target, sizeof(target));
    if (t->cols < 56) snprintf(badge, sizeof(badge), " %s ", BS_NAME);
    else snprintf(badge, sizeof(badge), " %s v%s ", BS_NAME, BS_VERSION);
    if (s->transport[0] && strcmp(s->transport, "direct") != 0) snprintf(via, sizeof(via), " [%s]", s->transport);
    tui_fmt_tok(s->last_stats.prompt_tokens + s->last_stats.completion_tokens, ub, sizeof(ub));
    tui_fmt_tok(context_window_for(&s->cfg, s->provider, s->model), cb, sizeof(cb));
    typedef struct { char lbl[16], val[56]; int vfg; } Met;
    Met mg[7]; size_t nm = 0;
    if (s->last_stats.has_stats) {
        if (s->last_stats.ttft_ms >= 1000.0) snprintf(mg[nm].val, sizeof(mg[nm].val), "%.1fs", s->last_stats.ttft_ms / 1000.0);
        else snprintf(mg[nm].val, sizeof(mg[nm].val), "%llums", (unsigned long long)(s->last_stats.ttft_ms + 0.5));
        snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "TTFT "); mg[nm++].vfg = C_FG_DARK;
        mg[nm].lbl[0] = '\0'; snprintf(mg[nm].val, sizeof(mg[nm].val), "%.0f tok/s", s->last_stats.decode_tok_s); mg[nm++].vfg = C_TEAL;
        if (s->total_cached > 0 || s->last_stats.cached_tokens > 0) { snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "cache "); snprintf(mg[nm].val, sizeof(mg[nm].val), "%.0f%%", s->last_stats.cache_hit_pct); mg[nm++].vfg = C_GREEN; }
        if (s->last_stats.spec_proposed > 0 && tui_fmt_spec_stats(s->last_stats.spec_accepted, s->last_stats.spec_proposed, mg[nm].val, sizeof(mg[nm].val))) { snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "spec "); mg[nm++].vfg = C_CYAN; }
    }
    if (t->n_bg_chats > 0) {
        size_t bbusy = tui_bg_busy_count(t) + (t->busy ? 1 : 0);
        if (bbusy > 0) { mg[nm].lbl[0] = '\0'; snprintf(mg[nm].val, sizeof(mg[nm].val), "%zu run / %zu ch", bbusy, 1 + t->n_bg_chats); mg[nm++].vfg = C_YELLOW; }
        else { snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "chats "); snprintf(mg[nm].val, sizeof(mg[nm].val), "%zu", 1 + t->n_bg_chats); mg[nm++].vfg = C_TEAL; }
    }
    if (s->cfg.max_agents > 0) { snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "ag "); snprintf(mg[nm].val, sizeof(mg[nm].val), "%zu", s->cfg.max_agents); mg[nm++].vfg = C_FG_DARK; }
    snprintf(mg[nm].lbl, sizeof(mg[nm].lbl), "ctx "); snprintf(mg[nm].val, sizeof(mg[nm].val), "%s/%s", ub, cb); mg[nm++].vfg = C_FG_DARK;

    snprintf(mpill, sizeof(mpill), " %s ", mode);
    for (size_t i = 0; mpill[i]; i++) mpill[i] = (char)toupper((unsigned char)mpill[i]);
    const char *dpill = t->cols < 64 ? " SESS " : " SESSIONS ";
    int fixed_rw = (int)strlen(mpill) + 1 + (int)strlen(dpill), mstart = 0, met_w = 0, mw[7];
    for (size_t i = 0; i < nm; i++) { mw[i] = (int)strlen(mg[i].lbl) + (int)strlen(mg[i].val); met_w += mw[i] + (i ? 3 : 0); }
    const char *hn = s->harness_badge[0] ? s->harness_badge : (s->harness[0] ? s->harness : "native"); int hpad = (int)tui_utf8_cols(hn, strlen(hn)) + 3, min_left = (int)strlen(badge) + hpad + 12;
    while ((size_t)mstart < nm && met_w + (met_w ? 1 : 0) + fixed_rw + min_left > t->cols) { met_w -= mw[mstart] + ((size_t)mstart + 1 < nm ? 3 : 0); mstart++; }
    if ((size_t)mstart >= nm) met_w = 0;
    int rw = (met_w ? met_w + 1 : 0) + fixed_rw, used = 0, max_tw = t->cols - rw - (int)strlen(badge) - hpad - (int)strlen(via) - 2;

    tui_b_mv(b, 1, 1); tui_b_fg(b, C_BG); tui_b_bg(b, C_GREEN); buf_puts(b, "\x1b[1m"); tui_b_clip(b, badge, t->cols - used, &used);
    tui_b_rst(b); tui_b_bg(b, C_BG_MAIN); if (used < t->cols) { buf_push_c(b, ' '); used++; } if (tui_render_harness_pill(t, b, &used, t->cols - rw - 2) > 0 && used < t->cols) { buf_push_c(b, ' '); used++; }
    if (max_tw >= 4 && used < t->cols) {
        int ms = used + 1; tui_b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m"); tui_b_clip(b, target, max_tw, &used);
        tui_b_rst(b); tui_b_bg(b, C_BG_MAIN); t->bar_model_x0 = ms; t->bar_model_x1 = used;
    }
    if (via[0] && t->cols - used - rw > 0) {
        tui_b_fg(b, !strcmp(s->transport, "peerd") ? C_CYAN : !strcmp(s->transport, "ssh") ? C_MAGENTA : C_DARK5);
        tui_b_clip(b, via, t->cols - used - rw, &used);
    }
    int pad = t->cols - used - rw; if (pad > 0) { tui_b_spaces(b, pad); used += pad; }
    for (size_t i = (size_t)mstart; i < nm; i++) {
        if (i > (size_t)mstart) { tui_b_fg(b, C_GUTTER); tui_b_clip(b, " \xe2\x94\x82 ", t->cols - used - fixed_rw - 1, &used); }
        if (mg[i].lbl[0]) { tui_b_fg(b, C_COMMENT); tui_b_clip(b, mg[i].lbl, t->cols - used - fixed_rw - 1, &used); }
        tui_b_fg(b, mg[i].vfg); tui_b_clip(b, mg[i].val, t->cols - used - fixed_rw - 1, &used);
    }
    if (met_w && used < t->cols - fixed_rw) { buf_push_c(b, ' '); used++; }
    if (used < t->cols) {
        int mx0 = used + 1; tui_b_fg(b, C_BG); tui_b_bg(b, tui_mode_ci(mode)); buf_puts(b, "\x1b[1m");
        tui_b_clip(b, mpill, t->cols - used, &used); tui_b_rst(b); tui_b_bg(b, C_BG_MAIN);
        if (used >= mx0) { t->bar_mode_x0 = mx0; t->bar_mode_x1 = used; }
    }
    if (used < t->cols) { buf_push_c(b, ' '); used++; }
    if (used < t->cols) {
        bool d_on = (t->modal.type == MODAL_PICKER && t->modal.dashboard); int dx0 = used + 1;
        tui_b_fg(b, d_on ? C_BG : C_TEAL); tui_b_bg(b, d_on ? C_TEAL : C_PBORDER); buf_puts(b, "\x1b[1m");
        tui_b_clip(b, dpill, t->cols - used, &used); tui_b_rst(b); tui_b_bg(b, C_BG_MAIN);
        if (used >= dx0) { t->bar_dash_x0 = dx0; t->bar_dash_x1 = used; }
    }
    if (used < t->cols) tui_b_spaces(b, t->cols - used);
    tui_b_rst(b);
}

static void render_welcome(TuiState *t, Buf *b, int y0, int y1) {
    int h = y1 - y0 + 1, bw = t->cols > 84 ? 84 : (t->cols < 36 ? t->cols : t->cols - 2);
    int lrows = t->ascii_only ? 5 : 6, bh = (lrows > 7 ? lrows : 7) + 4;
    if (bh > h - 1) bh = h - 1;
    if (bh < 5) return;
    int x = 1 + (t->cols - bw) / 2, y = y0 + (h > bh + 4 ? (h - bh - 4) / 3 : 0), pad_y = (bh >= (lrows > 7 ? lrows : 7) + 4) ? 2 : 1;
    draw_box(b, x, y, bw, bh, C_GUTTER, -1);
    const char *const *lg = t->ascii_only ? TUI_LOGO_ASCII : TUI_LOGO;
    for (int i = 0; i < lrows && pad_y + i < bh - 1; i++)
        tui_b_line(b, y + pad_y + i, x + 3, i < 3 ? C_TEAL : C_BLUE1, false, lg[i], bw - 6);
    if (bw >= 54) {
        int ix = x + (t->ascii_only ? 19 : 23), mw = x + bw - 2 - ix;
        char mlbl[260], l1[620];
        tui_format_model_label(&t->s->cfg, t->s->provider, t->s->effective_model[0] ? t->s->effective_model : t->s->model, t->s->variant, mlbl, sizeof(mlbl));
        snprintf(l1, sizeof(l1), "%s \xc2\xb7 harness %s \xc2\xb7 %.*s", mlbl, t->s->harness[0] ? t->s->harness : "native", 220, t->cwd_disp);
        static const struct { const char *lbl, *key; } sc[4] = {{"New session","ctrl+n"},{"Resume session","ctrl+r"},{"Changelog","/changelog"},{"Quit","ctrl+q"}};
        if (pad_y < bh - 1) {
            int wu = 0; tui_b_mv(b, y + pad_y, ix); tui_b_fg(b, C_FG); buf_puts(b, "\x1b[1m"); tui_b_clip(b, BS_NAME, mw, &wu);
            tui_b_rst(b); if (mw - wu > 3) { tui_b_fg(b, C_DARK5); tui_b_clip(b, "  v", mw - wu, &wu); tui_b_clip(b, BS_VERSION, mw - wu, &wu); }
            tui_b_rst(b);
        }
        if (pad_y + 1 < bh - 1) tui_b_line(b, y + pad_y + 1, ix, C_DARK5, false, l1, mw);
        t->welcome_x0 = ix; t->welcome_x1 = ix + mw - 1;
        for (int i = 0; i < 4 && pad_y + 3 + i < bh - 1; i++) {
            int row_y = y + pad_y + 3 + i, u = 0; char padlbl[32]; snprintf(padlbl, sizeof(padlbl), "%-18s", sc[i].lbl);
            t->welcome_y_sc[i] = row_y; tui_b_mv(b, row_y, ix); tui_b_fg(b, C_FG); tui_b_clip(b, padlbl, mw, &u);
            if (mw - u > 0) { tui_b_fg(b, C_DARK5); tui_b_clip(b, sc[i].key, mw - u, NULL); }
            tui_b_rst(b);
        }
    }
    int by = y + bh + 1; if (by > y1) return;
    tui_b_line(b, by++, x, C_DARK5, false, "Type a task, /help for commands, or drag text to copy.", bw);
    int avail = y1 - by + 1; if (avail <= 0) return;
    TuiRLines nl = {0};
    for (size_t i = 0; i < t->n_entries; i++) {
        if (t->entries[i].kind != ENT_NOTICE) continue;
        const char *tx = t->entries[i].text.data ? t->entries[i].text.data : "";
        int lvl = t->entries[i].level, fg = lvl == 2 ? C_RED : lvl == 1 ? C_YELLOW : (strstr(tx, " -> ") ? C_TEAL : C_DARK5);
        tui_wrap_plain(&nl, lvl == 2 ? "\xe2\x9c\x97 " : lvl == 1 ? "! " : "\xc2\xb7 ", "  ", tx, bw, fg, C_BG, false, false, false);
    }
    size_t st = nl.len > (size_t)avail ? nl.len - (size_t)avail : 0;
    for (size_t i = st; i < nl.len && by <= y1; i++) tui_render_md_line(b, by++, x, bw, &nl.lines[i]);
    tui_rlines_free(&nl);
}

static void modal_open_box(TuiState *t, Buf *b, int x, int y, int mw, int mh, int bd, int tfg, const char *title, int iw) {
    t->modal_x0 = x; t->modal_y0 = y; t->modal_x1 = x + mw - 1; t->modal_y1 = y + mh - 1;
    draw_box(b, x, y, mw, mh, bd, C_BG_MAIN); tui_b_line(b, y + 1, x + 2, tfg, true, title, iw);
}

static size_t list_vis_start(size_t idx, size_t total, size_t maxs) {
    if (maxs == 0 || total <= maxs) return 0;
    size_t st = idx > maxs / 2 ? idx - maxs / 2 : 0;
    return st + maxs > total ? total - maxs : st;
}
static void render_list_row(Buf *b, int ry, int x, int iw, int lw, bool act, const char *left, const char *right, int bg_norm) {
    if (act) tui_b_row_hl(b, ry, x + 1, iw + 2, C_BG_HL);
    tui_b_mv(b, ry, x + 2);
    if (act) tui_b_bg(b, C_BG_HL); else if (bg_norm >= 0) tui_b_bg(b, bg_norm);
    tui_b_fg(b, act ? C_TEAL : C_FG);
    int u = 0, lu = 0, lmax = lw < iw - 2 ? lw : (iw > 2 ? iw - 2 : 0);
    tui_b_clip(b, act ? "\xe2\x9d\xaf " : "  ", iw, &u); tui_b_clip(b, left ? left : "", lmax, &lu); u += lu; if (lu < lmax) { tui_b_spaces(b, lmax - lu); u += lmax - lu; }
    if (right && right[0] && iw - u > 2) {
        if (act) { tui_b_rst(b); tui_b_bg(b, C_BG_HL); } else if (bg_norm >= 0) { tui_b_rst(b); tui_b_bg(b, bg_norm); }
        tui_b_fg(b, act ? C_FG : C_COMMENT); buf_push_c(b, ' '); u++; tui_b_clip(b, right, iw - u, &u);
    }
    tui_b_rst(b);
}

static void render_modal(TuiState *t, Buf *b, int y0, int y1) {
    Modal *m = &t->modal; int mw = t->cols - 4;
    if (m->type == MODAL_TEXT) mw = mw > 108 ? 108 : (mw < 40 ? t->cols : mw);
    else if (m->type == MODAL_PICKER && m->dashboard && !t->screen_minimal) mw = t->cols - 2;
    else mw = mw > 96 ? 96 : (mw < 32 ? t->cols : mw);
    if (mw > t->cols) mw = t->cols;
    int x = 1 + (t->cols - mw) / 2, ah = y1 - y0 + 1, iw = mw - 4;
    if (m->type == MODAL_APPROVAL) {
        int mh = ah < 12 ? ah : 12, y = y1 - mh + 1, r = y + 2;
        modal_open_box(t, b, x, y, mw, mh, C_YELLOW, C_YELLOW, "Permission requested", iw);
        char ln[360]; snprintf(ln, sizeof(ln), "%s %s", m->app_tool, m->app_summary); tui_b_line(b, r++, x + 2, C_ORANGE, false, ln, iw);
        if (m->app_detail[0] && r < y + mh - 5) tui_b_line(b, r++, x + 2, m->app_detail[0] == '+' ? C_GREEN : m->app_detail[0] == '-' ? C_RED : C_COMMENT, false, m->app_detail, iw);
        if (r + (m->app_confirm_always ? 3 : (m->app_remember ? 3 : 2)) < y + mh - 2) r++;
        if (m->app_confirm_always) {
            if (r < y + mh - 2) tui_b_line(b, r++, x + 2, C_YELLOW, true, "Allow always for this session? y/N", iw);
            t->modal_list_y0 = r;
            if (r < y + mh - 2) tui_b_line(b, r++, x + 2, !m->app_yes_sel ? C_TEAL : C_FG_DARK, false, !m->app_yes_sel ? "\xe2\x9d\xaf No, go back (n)" : "  No, go back (n)", iw);
            if (r < y + mh - 2) tui_b_line(b, r++, x + 2, m->app_yes_sel ? C_TEAL : C_FG_DARK, false, m->app_yes_sel ? "\xe2\x9d\xaf Yes, allow always (y)" : "  Yes, allow always (y)", iw);
        } else {
            static const char *lbls[3] = {"Allow once (y)", "Allow always for this session (a)", "Deny (n)"};
            int nopt = m->app_remember ? 3 : 2; t->modal_list_y0 = r;
            for (int i = 0; i < nopt && r < y + mh - 2; i++) {
                bool sel = (i == m->app_sel); char opt[64];
                snprintf(opt, sizeof(opt), "%s%s", sel ? "\xe2\x9d\xaf " : "  ", (!m->app_remember && i == 1) ? lbls[2] : lbls[i]);
                tui_b_line(b, r++, x + 2, sel ? C_TEAL : C_FG_DARK, sel, opt, iw);
            }
        }
        t->modal_list_y1 = r > t->modal_list_y0 ? r - 1 : 0;
        if (m->app_note[0] && r < y + mh - 2) tui_b_line(b, r++, x + 2, C_YELLOW, false, m->app_note, iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->app_confirm_always ? "y/n \xc2\xb7 Enter \xc2\xb7 Esc back" : "y/a/n \xc2\xb7 Enter \xc2\xb7 Esc deny", iw);
    } else if (m->type == MODAL_PICKER) {
        size_t sfilt[256], *filt = m->n_items > 256 ? (size_t *)malloc(m->n_items * sizeof(size_t)) : sfilt;
        size_t nf = (m->n_items && filt) ? tui_picker_filtered_indices(m, filt, m->n_items) : 0;
        if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
        int max_mh = ah > 24 ? 24 : ah, want = (int)(nf ? nf : 1) + 4 + (m->body[0] ? 1 : 0) + (m->searchable ? 1 : 0);
        int mh = (m->dashboard && !t->screen_minimal) ? ah : (want < 7 ? 7 : (want > max_mh ? max_mh : want));
        if (mh > ah) mh = ah;
        int y = y0 + (ah - mh) / 2, r = y + 2;
        modal_open_box(t, b, x, y, mw, mh, C_PB_ACT, C_TEAL, m->title, iw);
        if (m->body[0] && r + 3 < y + mh) tui_b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        if (m->searchable && r + 2 < y + mh) {
            bool f_act = !m->dashboard || m->filter_focus; t->modal_filter_y = r;
            tui_b_mv(b, r++, x + 2); tui_b_bg(b, C_BG_MAIN); tui_b_fg(b, f_act ? C_TEAL : C_DARK5); buf_puts(b, "/ ");
            if (m->input.len > 0) { tui_b_fg(b, f_act ? C_FG : C_FG_DARK); tui_b_clip(b, m->input.data, iw - 4, NULL); if (f_act) { tui_b_bg(b, C_FG_DARK); buf_push_c(b, ' '); } }
            else { tui_b_fg(b, C_DARK5); tui_b_clip(b, (m->dashboard && !m->filter_focus) ? "Ctrl+F to filter sessions..." : "type to filter...", iw - 4, NULL); if (m->dashboard && m->filter_focus) { tui_b_bg(b, C_FG_DARK); buf_push_c(b, ' '); } }
            tui_b_rst(b);
        }
        int lr = y + mh - 2 - r; if (lr < 1) lr = 1;
        size_t st = list_vis_start(m->pick_idx, nf, (size_t)lr);
        t->modal_list_y0 = r; t->modal_list_y1 = r + lr - 1; t->modal_vis_start = st;
        int lw = iw > 60 ? 36 : iw / 2; if (lw < 14) lw = 14;
        size_t drawn = 0;
        if (nf == 0) tui_b_line(b, r, x + 2, C_COMMENT, false, m->dashboard ? "No matching sessions" : (m->searchable ? "No matching models (Enter uses typed id)" : "No items"), iw);
        for (size_t i = 0; i < (size_t)lr && st + i < nf; i++, drawn++) render_list_row(b, r + (int)i, x, iw, lw, st + i == m->pick_idx, m->items[filt[st + i]].label, m->items[filt[st + i]].hint, C_BG_MAIN);
        t->modal_vis_count = drawn; if (filt != sfilt) free(filt);
        const char *mfoot = m->dashboard ? (m->filter_focus ? "Filtering \xc2\xb7 Enter open \xc2\xb7 Ctrl+F/Tab prompt \xc2\xb7 Esc" : "Type below + Enter new chat \xc2\xb7 \xe2\x86\x91\xe2\x86\x93/Enter open \xc2\xb7 Ctrl+F filter") : (m->searchable ? "Type filter \xc2\xb7 \xe2\x86\x91\xe2\x86\x93/Enter \xc2\xb7 Esc" : "\xe2\x86\x91\xe2\x86\x93/Enter \xc2\xb7 Esc");
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, mfoot, iw);
    } else if (m->type == MODAL_TEXT) {
        int mh = ah > 8 ? ah - 1 : ah, y = y0 + (ah - mh) / 2, ih = mh - 4; if (ih < 1) ih = 1;
        size_t mo = m->n_tlines > (size_t)ih ? m->n_tlines - (size_t)ih : 0; if (m->text_off > mo) m->text_off = mo;
        modal_open_box(t, b, x, y, mw, mh, C_GUTTER, C_TEAL, m->title, iw);
        for (int i = 0; i < ih && m->text_off + (size_t)i < m->n_tlines; i++) tui_b_line(b, y + 2 + i, x + 2, C_FG, false, m->tlines[m->text_off + (size_t)i], iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->n_tlines > (size_t)ih ? "\xe2\x86\x91\xe2\x86\x93/PgUp/wheel \xc2\xb7 Esc/q" : "Esc/q close", iw);
    } else if (m->type == MODAL_INPUT) {
        int mh = ah < 8 ? ah : 8, y = y0 + (ah - mh) / 2, r = y + 2;
        modal_open_box(t, b, x, y, mw, mh, C_TEAL, C_TEAL, m->title, iw);
        if (m->body[0] && r < y + mh - 2) tui_b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        if (r < y + mh - 2) {
            tui_b_mv(b, r++, x + 2); tui_b_fg(b, C_TEAL); buf_puts(b, "\xe2\x80\xba "); tui_b_fg(b, C_FG);
            if (m->secret) { size_t lim = iw > 4 ? (size_t)(iw - 4) : 0; if (lim > 48) lim = 48; size_t n = m->input.len > lim ? lim : m->input.len; for (size_t k = 0; k < n; k++) buf_puts(b, "\xe2\x80\xa2"); }
            else if (m->input.data) tui_b_clip(b, m->input.data, iw - 4, NULL);
            tui_b_bg(b, C_FG_DARK); buf_push_c(b, ' '); tui_b_rst(b);
        }
        if (m->err[0] && r < y + mh - 2) tui_b_line(b, r++, x + 2, C_RED, false, m->err, iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->hint[0] ? m->hint : "Enter submit \xc2\xb7 Esc cancel", iw);
    }
}

static void render_queue_bar(TuiState *t, Buf *b, int queue_y, size_t nshow, int extra) {
    if (nshow == 0) return;
    t->queue_y0 = queue_y; t->queue_y1 = queue_y + (int)nshow + extra - 1; t->n_queue_vis = nshow;
    int max_x = t->cols - 1, send_x0 = max_x - 16, edit_x0 = send_x0 + 7, can_x0 = edit_x0 + 7;
    bool show_btns = (max_x >= 36);
    for (size_t qi = 0; qi < nshow; qi++) {
        int ry = queue_y + (int)qi, u = 0; char pfx[36]; snprintf(pfx, sizeof(pfx), "  \xe2\x97\xb7 Q%zu: ", qi + 1);
        tui_b_mv(b, ry, 1); tui_b_fg(b, C_YELLOW); tui_b_clip(b, pfx, max_x, &u);
        int mp = show_btns ? (send_x0 - u - 2) : (max_x - u);
        if (mp > 0 && t->queue[qi]) { tui_b_fg(b, C_FG_DARK); tui_b_clip_oneline(b, t->queue[qi], strlen(t->queue[qi]), mp); }
        if (show_btns) {
            tui_b_mv(b, ry, send_x0); tui_b_fg(b, C_GREEN); buf_puts(b, "\x1b[1m[Send]"); tui_b_rst(b);
            tui_b_mv(b, ry, edit_x0); tui_b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m[Edit]"); tui_b_rst(b);
            tui_b_mv(b, ry, can_x0); tui_b_fg(b, C_RED); buf_puts(b, "[\xc3\x97]");
            t->queue_vis_idx[qi] = qi; t->queue_send_x0[qi] = send_x0; t->queue_send_x1[qi] = send_x0 + 5;
            t->queue_edit_x0[qi] = edit_x0; t->queue_edit_x1[qi] = edit_x0 + 5; t->queue_cancel_x0[qi] = can_x0; t->queue_cancel_x1[qi] = can_x0 + 2;
        }
        tui_b_rst(b);
    }
    if (extra) { char ebuf[64]; snprintf(ebuf, sizeof(ebuf), "  \xe2\x97\xb7 +%zu more queued (/queue)", t->n_queue - nshow); tui_b_mv(b, queue_y + (int)nshow, 1); tui_b_fg(b, C_DARK5); tui_b_clip(b, ebuf, max_x, NULL); tui_b_rst(b); }
}

static void render_dropdown(TuiState *t, Buf *b, int drop_y, int drop_h) {
    t->drop_y0 = drop_y; t->drop_y1 = drop_y + drop_h - 1;
    tui_draw_box_titled(b, 1, drop_y, t->cols, drop_h, C_PBORDER, -1, t->drop_title, C_TEAL);
    size_t maxs = (size_t)(drop_h - 2), st = list_vis_start(t->drop_idx, t->n_drop, maxs);
    t->drop_vis_start = st;
    int iw = t->cols - 4, lw = t->drop_wide ? (iw > 72 ? 42 : iw / 2) : 20; if (lw < 12) lw = 12;
    size_t drawn = 0;
    for (size_t i = 0; i < maxs && st + i < t->n_drop; i++, drawn++)
        render_list_row(b, drop_y + 1 + (int)i, 1, iw, lw, st + i == t->drop_idx, t->drop[st + i].left, t->drop[st + i].right, -1);
    t->drop_vis_count = drawn;
}

static void render_footer(TuiState *t, Buf *b, int footer_y) {
    int max_x = t->cols - 1; if (max_x < 2) return;
    tui_b_mv(b, footer_y, 1);
    if (t->toast[0] && now_ms() < t->toast_until_ms) { tui_b_line(b, footer_y, 2, C_YELLOW, false, t->toast, max_x - 1); return; }
    t->toast[0] = '\0';
    typedef struct { const char *k, *d; int act; } FHint;
    static const FHint FH_CHAT[] = {{"\xe2\x86\x91\xe2\x86\x93","select",FA_PREV_ENT},{"Enter","fold",FA_TOGGLE_ENT},{"Ctrl+O","all",FA_EXPAND_ALL},{"Tab","prompt",FA_PROMPT},{"F1","help",FA_HELP}};
    static const FHint FH_IDLE[] = {{"Enter","send",FA_SUBMIT},{"/","cmds",FA_CMD},{"Shift+Tab","mode",FA_MODE},{"F3","sessions",FA_DASH},{"F1","help",FA_HELP}};
    static const FHint FH_BUSY[] = {{"Enter","queue",FA_SUBMIT},{"Ctrl+B","bg",0},{"Ctrl+C","stop",0},{"F1","help",FA_HELP}};
    FHint items[8]; size_t nfh = 0, nsrc = (t->focus == 1) ? 5 : (t->busy ? 4 : 5);
    const FHint *src = (t->focus == 1) ? FH_CHAT : (t->busy ? FH_BUSY : FH_IDLE);
    for (size_t i = 0; i < nsrc && nfh < 8; i++) {
        if (t->n_subagents > 0 && i == 2) items[nfh++] = (FHint){"Ctrl+G", "agents", FA_SUBAGENT};
        FHint h = src[i];
        if (t->focus == 1 && h.act == FA_TOGGLE_ENT && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries && t->entries[t->sel_entry].kind == ENT_SUBAGENT) h.d = "open";
        items[nfh++] = h;
    }
    int used = 1; buf_push_c(b, ' ');
    for (size_t i = 0; i < nfh; i++) {
        int need = (i > 0 ? 3 : 0) + (int)tui_utf8_cols(items[i].k, strlen(items[i].k)) + 1 + (int)tui_utf8_cols(items[i].d, strlen(items[i].d));
        if (used + need > max_x) break;
        if (i > 0) { tui_b_fg(b, C_GUTTER); tui_b_clip(b, " \xc2\xb7 ", max_x - used, &used); }
        int x0 = used + 1;
        tui_b_fg(b, items[i].act == FA_SUBAGENT ? C_TEAL : C_FG_DARK); tui_b_clip(b, items[i].k, max_x - used, &used);
        tui_b_fg(b, C_COMMENT); tui_b_clip(b, ":", max_x - used, &used); tui_b_clip(b, items[i].d, max_x - used, &used);
        t->footer_x0[t->n_footer_hints] = x0; t->footer_x1[t->n_footer_hints] = used; t->footer_act[t->n_footer_hints++] = items[i].act;
    }
    if (t->branch[0] && used + (int)tui_utf8_cols(t->branch, strlen(t->branch)) + 4 <= max_x) {
        tui_b_fg(b, C_MAGENTA); tui_b_clip(b, "  [", max_x - used, &used); tui_b_clip(b, t->branch, max_x - used, &used); tui_b_clip(b, "]", max_x - used, &used);
    }
    tui_b_rst(b);
}

void tui_handle_modal_click(TuiState *t, int mx, int my) {
    if (t->modal.type == MODAL_SUBAGENT) { tui_subagent_handle_click(t, mx, my); return; }
    if (t->modal.type == MODAL_PICKER && t->modal.dashboard) {
        if (t->modal_filter_y > 0 && my == t->modal_filter_y && mx >= t->modal_x0 && mx <= t->modal_x1) { t->modal.filter_focus = true; return; }
        if (t->prompt_y0 > 0 && my >= t->prompt_y0 && my <= t->prompt_y1) { t->modal.filter_focus = false; return; }
    }
    if (mx < t->modal_x0 || mx > t->modal_x1 || my < t->modal_y0 || my > t->modal_y1) { if (t->modal.type != MODAL_APPROVAL) tui_modal_clear(&t->modal); return; }
    if (t->modal.type == MODAL_PICKER && t->modal_list_y0 > 0 && my >= t->modal_list_y0 && my <= t->modal_list_y1) {
        size_t off = (size_t)(my - t->modal_list_y0);
        if (off < t->modal_vis_count) { t->modal.pick_idx = t->modal_vis_start + off; if (t->modal.dashboard) t->modal.filter_focus = true; KeyEv ev = { .code = K_ENTER }; tui_handle_modal_key(t, &ev); }
    } else if (t->modal.type == MODAL_APPROVAL && t->modal_list_y0 > 0 && my >= t->modal_list_y0 && my <= t->modal_list_y1) {
        int idx = my - t->modal_list_y0, nopt = t->modal.app_confirm_always ? 2 : (t->modal.app_remember ? 3 : 2);
        if (idx >= 0 && idx < nopt) {
            uint64_t now = now_ms(); t->modal.app_hot_ch = 0; t->modal.app_typed = false; t->modal.app_note[0] = '\0';
            if (t->modal.app_confirm_always) { t->modal.app_yes_sel = (idx == 1); if (now >= t->modal.app_armed_ms) { t->modal_list_y0 = t->modal_list_y1 = 0; t->modal.app_confirm_always = false; if (idx == 1) tui_apply_approval(t, APPROVE_ALWAYS); } }
            else { t->modal.app_sel = idx; if (now >= t->modal.app_armed_ms) { t->modal_list_y0 = t->modal_list_y1 = 0; ApprovalDecision d = t->modal.app_remember ? (idx == 0 ? APPROVE_ONCE : idx == 1 ? APPROVE_ALWAYS : APPROVE_DENY) : (idx == 0 ? APPROVE_ONCE : APPROVE_DENY); if (d == APPROVE_ALWAYS) { t->modal.app_confirm_always = true; t->modal.app_yes_sel = false; t->modal.app_from_key = false; t->modal.app_armed_ms = now + DIALOG_ARM_MS; } else tui_apply_approval(t, d); } }
        }
    }
}

void tui_handle_footer_click(TuiState *t, int mx) {
    for (size_t i = 0; i < t->n_footer_hints; i++) {
        if (mx < t->footer_x0[i] || mx > t->footer_x1[i]) continue;
        switch (t->footer_act[i]) {
        case FA_PREV_ENT: if (t->sel_entry > 0) t->sel_entry--; break;
        case FA_TOGGLE_ENT: if (t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries) { Entry *e = &t->entries[t->sel_entry]; if (e->kind == ENT_SUBAGENT && e->subagent_idx >= 0) tui_subagent_open_modal(t, e->subagent_idx); else e->expanded = !e->expanded; } break;
        case FA_EXPAND_ALL: t->expand_all = !t->expand_all; tui_set_toast(t, t->expand_all ? "expanded blocks" : "collapsed blocks"); break;
        case FA_PROMPT: t->focus = 0; break;
        case FA_MODE: tui_cycle_mode(t); break;
        case FA_HELP: tui_open_keyhelp(t, false); break;
        case FA_SUBMIT: tui_submit_prompt(t); break;
        case FA_CMD: buf_clear(&t->prompt); t->cursor = 0; t->psel_anchor = -1; tui_prompt_ins(&t->prompt, &t->cursor, "/", 1); t->focus = 0; tui_rebuild_dropdown(t); break;
        case FA_CHAT: t->focus = 1; if (t->sel_entry < 0 && t->n_entries) t->sel_entry = (int)t->n_entries - 1; break;
        case FA_DASH: tui_toggle_dashboard(t); break;
        case FA_SUBAGENT: tui_subagent_open_latest(t); break;
        default: break;
        }
        return;
    }
}

static void render_prompt_row(Buf *b, int ry, const char *pin, const PromptRow *pr, bool p_act, bool p_foc, size_t idx, size_t slo, size_t shi, bool has_sel) {
    tui_b_mv(b, ry, 2); tui_b_fg(b, p_act ? C_TEAL : C_DARK3); buf_puts(b, "\x1b[1m"); buf_puts(b, idx == 0 ? " \xe2\x9d\xaf " : "   "); tui_b_rst(b);
    int fg = p_foc ? C_FG : C_FG_DARK;
    if (!has_sel || pr->end_b <= slo || pr->start_b >= shi) { tui_b_fg(b, fg); if (pr->end_b > pr->start_b) buf_push(b, pin + pr->start_b, pr->end_b - pr->start_b); }
    else {
        size_t s0 = pr->start_b < slo ? slo : pr->start_b, s1 = pr->end_b < shi ? pr->end_b : shi;
        if (s0 > pr->start_b) { tui_b_fg(b, fg); buf_push(b, pin + pr->start_b, s0 - pr->start_b); }
        if (s1 > s0) { tui_b_bg(b, C_BLUE); tui_b_fg(b, C_BG); buf_push(b, pin + s0, s1 - s0); tui_b_rst(b); }
        if (pr->end_b > s1) { tui_b_fg(b, fg); buf_push(b, pin + s1, pr->end_b - s1); }
    }
    tui_b_rst(b);
}

void tui_render_ui(TuiState *t) {
    tui_reset_hitboxes(t);
    Buf *b = &t->out_buf; buf_clear(b);
    if (t->cols < 20 || t->rows < 8) {
        if (t->cols > 0 && t->rows > 0) { tui_b_mv(b, 1, 1); tui_b_fg(b, C_YELLOW); tui_b_clip(b, "Resize terminal", t->cols, NULL); tui_b_rst(b); }
        tui_flush_frame(t); return;
    }
    if (t->modal.type == MODAL_SUBAGENT) { tui_render_subagent_modal(t, b); tui_flush_frame(t); return; }
    render_status_bar(t, b);

    int pw = tui_prompt_width(t); const char *pin = t->prompt.data ? t->prompt.data : ""; size_t plen = t->prompt.len;
    PromptLayout pl; tui_build_prompt_layout(pin, plen, t->cursor, pw, &pl);
    int avail = t->rows - 2, pmax = t->rows / 4; if (pmax < 1) pmax = 1; if (pmax > 6) pmax = 6;
    int vis_p = (int)pl.n_rows < pmax ? (int)pl.n_rows : pmax; if (vis_p + 2 > avail) vis_p = avail > 2 ? avail - 2 : 1;
    int prompt_h = vis_p + 2, rem = avail > prompt_h ? avail - prompt_h : 0, attach_h = (t->n_pending_imgs > 0 && rem > 0) ? 1 : 0; rem -= attach_h;
    size_t nshow = t->n_queue > MAX_QUEUE_VIS ? MAX_QUEUE_VIS : t->n_queue;
    int extra_q = t->n_queue > MAX_QUEUE_VIS ? 1 : 0, queue_h = t->n_queue > 0 ? ((int)nshow + extra_q) : 0;
    if (queue_h > rem) { queue_h = rem > 0 ? rem : 0; extra_q = (queue_h >= 2 && t->n_queue > (size_t)(queue_h - 1)) ? 1 : 0; nshow = (size_t)(queue_h - extra_q); }
    rem -= queue_h;
    int drop_h = (t->modal.type == MODAL_NONE && t->n_drop > 0 && rem >= 3) ? ((t->n_drop > 8 ? 8 : (int)t->n_drop) + 2) : 0;
    if (drop_h > rem) drop_h = rem >= 3 ? rem : 0;
    rem -= drop_h; int drawer_h = tui_reasoning_drawer_height(t, rem); rem -= drawer_h;
    int footer_y = t->rows, prompt_y = footer_y - prompt_h, attach_y = prompt_y - attach_h, queue_y = attach_y - queue_h, drop_y = queue_y - drop_h, drawer_y = drop_y - drawer_h, body_y0 = 2, body_y1 = drawer_y - 1;

    if (body_y1 >= body_y0) {
        t->chat_y0 = body_y0; t->chat_y1 = body_y1;
        bool has_chat = false; for (size_t i = 0; i < t->n_entries; i++) if (t->entries[i].kind != ENT_NOTICE) { has_chat = true; break; }
        if (!has_chat) { t->chat_vis_start = 0; render_welcome(t, b, body_y0, body_y1); }
        else {
            TuiRLines cl = {0}; tui_build_transcript(t, t->cols - 1, &cl); t->total_chat_lines = cl.len;
            size_t bh = (size_t)(body_y1 - body_y0 + 1), max_sc = cl.len > bh ? cl.len - bh : 0;
            if (t->sel_scroll_dirty && t->focus == 1 && t->sel_entry >= 0) {
                t->sel_scroll_dirty = false;
                for (size_t si = 0; si < t->n_spans; si++) if (t->spans[si].entry_idx == t->sel_entry) {
                    size_t sl = (size_t)t->spans[si].start_line, el = (size_t)t->spans[si].end_line, ce = cl.len > t->scroll_from_bottom ? cl.len - t->scroll_from_bottom : 0, cs = ce > bh ? ce - bh : 0;
                    if (sl < cs) t->scroll_from_bottom = cl.len > sl + bh ? cl.len - (sl + bh) : max_sc;
                    else if (el > ce) t->scroll_from_bottom = cl.len > el ? cl.len - el : 0;
                    break;
                }
            }
            if (t->scroll_from_bottom > max_sc) t->scroll_from_bottom = max_sc;
            size_t end = cl.len - t->scroll_from_bottom, start = end > bh ? end - bh : 0; t->chat_vis_start = start;
            int sl0 = t->csel_l0, sc0 = t->csel_c0, sl1 = t->csel_l1, sc1 = t->csel_c1;
            if (sl0 > sl1 || (sl0 == sl1 && sc0 > sc1)) { int tl = sl0, tc = sc0; sl0 = sl1; sc0 = sc1; sl1 = tl; sc1 = tc; }
            for (size_t i = start; i < end; i++) {
                int c0 = -1, c1 = -1;
                if (t->csel_active && (int)i >= sl0 && (int)i <= sl1) { c0 = ((int)i == sl0) ? sc0 : 0; c1 = ((int)i == sl1) ? sc1 : t->cols; }
                tui_render_md_line_sel(b, body_y0 + (int)(i - start), 1, t->cols - 1, &cl.lines[i], c0, c1);
            }
            tui_rlines_free(&cl);
        }
    } else body_y1 = body_y0;

    if (drop_h > 0) { render_dropdown(t, b, drop_y, drop_h); } if (drawer_h > 0) { tui_render_reasoning_drawer(t, b, drawer_y, drawer_h); } if (queue_h > 0) { render_queue_bar(t, b, queue_y, nshow, extra_q); }
    if (attach_h > 0) {
        size_t ni = 0, np = 0; char noun[64], abuf[80]; tui_count_attach_kinds(t->pending_imgs, t->n_pending_imgs, &ni, &np); tui_format_attach_noun(ni, np, false, noun, sizeof(noun));
        snprintf(abuf, sizeof(abuf), "%s%s attached", t->n_pending_imgs == 1 ? "1 " : "", noun);
        const char *tag = (np > 0 && ni == 0) ? "  [pdf] " : (ni > 0 && np == 0) ? "  [img] " : "  [att] ";
        int au = 0; t->attach_y = attach_y; tui_b_mv(b, attach_y, 1);
        tui_b_fg(b, C_TEAL); tui_b_clip(b, tag, t->cols - 1 - au, &au); tui_b_fg(b, C_FG_DARK); tui_b_clip(b, abuf, t->cols - 1 - au, &au);
        int clr_start = au + 4; tui_b_fg(b, C_DARK3); tui_b_clip(b, "   /image clear", t->cols - 1 - au, &au); tui_b_rst(b);
        if (au >= clr_start) { t->attach_clr_x0 = clr_start; t->attach_clr_x1 = au; }
    }

    bool dash_on = (t->modal.type == MODAL_PICKER && t->modal.dashboard), dash_p = dash_on && !t->modal.filter_focus;
    bool p_act = dash_p || (t->modal.type == MODAL_NONE && t->focus == 0 && !t->busy), p_foc = dash_p || (t->modal.type == MODAL_NONE && t->focus == 0);
    t->prompt_y0 = prompt_y; t->prompt_y1 = prompt_y + prompt_h - 1;
    char ptitle[224] = ""; int ptfg = C_YELLOW; size_t nsub = bs_agent_active_sub_count(t->s);
    if (dash_on) { snprintf(ptitle, sizeof(ptitle), " New chat \xc2\xb7 Enter sends \xc2\xb7 \xe2\x86\x91\xe2\x86\x93 sessions \xc2\xb7 Ctrl+F filter "); ptfg = dash_p ? C_TEAL : C_DARK5; }
    else if (t->busy) {
        char db[24], tps[32] = "", bgs[36] = "", subs[36] = "", ed[40] = ""; tui_fmt_dur(now_ms() - t->turn_start_ms, db, sizeof(db));
        if (t->s->last_stats.has_stats && t->s->last_stats.decode_tok_s > 0.0) snprintf(tps, sizeof(tps), " \xc2\xb7 %.0f tok/s", t->s->last_stats.decode_tok_s);
        size_t nbg = t->s->tctx.bg_jobs ? bg_active_count(t->s->tctx.bg_jobs) : 0;
        if (nbg > 0) snprintf(bgs, sizeof(bgs), " \xc2\xb7 %zu bg", nbg);
        if (nsub > 0) snprintf(subs, sizeof(subs), " \xc2\xb7 %zu sub", nsub);
        if (t->editing_queue_idx >= 0) snprintf(ed, sizeof(ed), " \xc2\xb7 edit #%lld", (long long)(t->editing_queue_idx + 1));
        snprintf(ptitle, sizeof(ptitle), " %s %s%s%s%s%s ", TUI_SPIN[t->tick % 10], db, tps, bgs, subs, ed); ptfg = C_MAGENTA;
        tui_append_reasoning_status(t, ptitle, sizeof(ptitle));
    } else if (t->editing_queue_idx >= 0) snprintf(ptitle, sizeof(ptitle), " editing queued #%lld ", (long long)(t->editing_queue_idx + 1));
    else if (nsub > 0) { snprintf(ptitle, sizeof(ptitle), " %s %zu sub running ", TUI_SPIN[t->tick % 10], nsub); ptfg = C_TEAL; }
    tui_draw_box_titled(b, 1, prompt_y, t->cols, prompt_h, p_act ? C_PB_ACT : C_PBORDER, -1, ptitle[0] ? ptitle : NULL, ptfg);

    size_t max_ps = pl.n_rows > (size_t)vis_p ? pl.n_rows - (size_t)vis_p : 0;
    if (t->prompt_scroll > max_ps) t->prompt_scroll = max_ps;
    if (pl.crow < t->prompt_scroll) t->prompt_scroll = pl.crow;
    if (pl.crow >= t->prompt_scroll + (size_t)vis_p) t->prompt_scroll = pl.crow - (size_t)vis_p + 1;
    size_t skip = t->prompt_scroll, slo = 0, shi = 0; bool has_psel = tui_psel_bounds(t, &slo, &shi);
    for (int i = 0; i < vis_p && skip + (size_t)i < pl.n_rows; i++)
        render_prompt_row(b, prompt_y + 1 + i, pin, &pl.rows[skip + (size_t)i], p_act, p_foc, skip + (size_t)i, slo, shi, has_psel);
    if (p_foc && pl.crow >= skip && pl.crow < skip + (size_t)vis_p && 5 + pl.ccol < t->cols - 1) {
        tui_b_mv(b, prompt_y + 1 + (int)(pl.crow - skip), 5 + pl.ccol); tui_b_fg(b, C_BG); tui_b_bg(b, C_FG_DARK);
        if (t->cursor < plen && pin[t->cursor] != '\n') buf_push(b, pin + t->cursor, tui_utf8_next(pin, plen, t->cursor) - t->cursor);
        else buf_push_c(b, ' ');
        tui_b_rst(b);
    }
    tui_prompt_layout_free(&pl);
    render_footer(t, b, footer_y);
    if (t->modal.type != MODAL_NONE) { int my1 = (body_y1 - body_y0 + 1 < 5 && t->rows > 6) ? (t->rows - 1) : body_y1; if (my1 - body_y0 + 1 >= 5) render_modal(t, b, body_y0, my1); }
    tui_flush_frame(t);
}
