#include "tui_internal.h"
#include "../tools/bgjobs.h"

static int valid_ci(int ci, int fb) { return (ci >= 0 && ci < 23) ? ci : fb; }

static void clip_span_n(Buf *b, const char *s, size_t len, int mc, int *used) {
    if (!s || mc <= 0) return;
    size_t i = 0; int u = 0;
    while (i < len && u < mc) {
        if (s[i] == '\n' || s[i] == '\r') { i++; continue; }
        size_t nx = tui_utf8_next(s, len, i); buf_push(b, s + i, nx - i); u++; i = nx;
    }
    if (used) *used += u;
}

void tui_render_md_line(Buf *b, int row, int x0, int max_cols, const MdLine *rl) {
    if (max_cols <= 0) return;
    tui_b_mv(b, row, x0);
    int used = 0, lbg = rl->has_line_bg ? valid_ci(rl->line_bg, C_BG) : C_BG;
    for (size_t si = 0; si < rl->n_spans && used < max_cols; si++) {
        const MdSpan *sp = &rl->spans[si];
        if (si > 0) tui_b_rst(b);
        if (sp->has_bg) tui_b_bg(b, valid_ci(sp->bg, C_BG));
        else if (rl->has_line_bg) tui_b_bg(b, lbg);
        tui_b_fg(b, valid_ci(sp->fg, C_FG));
        if (sp->bold) buf_puts(b, "\x1b[1m");
        if (sp->italic) buf_puts(b, "\x1b[3m");
        if (sp->underline) buf_puts(b, "\x1b[4m");
        if (sp->strike) buf_puts(b, "\x1b[9m");
        clip_span_n(b, sp->text, sp->len, max_cols - used, &used);
    }
    if (rl->has_line_bg && used < max_cols) { tui_b_rst(b); tui_b_bg(b, lbg); tui_b_spaces(b, max_cols - used); }
    tui_b_rst(b);
}

void tui_draw_box_titled(Buf *b, int x, int y, int w, int h, int bd, int bg, const char *title, int tfg) {
    if (w < 2 || h < 2) return;
    int tlen = (title && *title) ? (int)tui_utf8_cols(title, strlen(title)) : 0;
    if (tlen > w - 4) tlen = 0;
    for (int r = 0; r < h; r++) {
        tui_b_mv(b, y + r, x);
        if (bg < 0) tui_b_rst(b); else tui_b_bg(b, bg);
        tui_b_fg(b, bd);
        if (r == 0) {
            buf_puts(b, "\xe2\x95\xad");
            if (tlen > 0) {
                buf_puts(b, "\xe2\x94\x80"); tui_b_fg(b, tfg); buf_puts(b, "\x1b[1m");
                tui_b_clip(b, title, w - 4, NULL); tui_b_rst(b);
                if (bg >= 0) tui_b_bg(b, bg);
                tui_b_fg(b, bd);
                for (int c = 2 + tlen; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            } else for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80");
            buf_puts(b, "\xe2\x95\xae");
        } else if (r == h - 1) {
            buf_puts(b, "\xe2\x95\xb0"); for (int c = 1; c < w - 1; c++) buf_puts(b, "\xe2\x94\x80"); buf_puts(b, "\xe2\x95\xaf");
        } else { buf_puts(b, "\xe2\x94\x82"); tui_b_spaces(b, w - 2); buf_puts(b, "\xe2\x94\x82"); }
        tui_b_rst(b);
    }
}
static void draw_box(Buf *b, int x, int y, int w, int h, int bd, int bg) { tui_draw_box_titled(b, x, y, w, h, bd, bg, NULL, C_TEAL); }

static void render_status_bar(TuiState *t, Buf *b) {
    AgentSession *s = t->s; const char *mode = mode_id_name(s->tctx.mode);
    char target[260], badge[48], via[80] = "", ctxs[48], mpill[32], ub[24], cb[24];
    tui_format_model_label(&s->cfg, s->provider, s->model, s->variant, target, sizeof(target));
    snprintf(badge, sizeof(badge), " %s v%s ", BS_NAME, BS_VERSION);
    if (s->transport[0] && strcmp(s->transport, "direct") != 0) snprintf(via, sizeof(via), " [%s]", s->transport);
    tui_fmt_tok(s->last_stats.prompt_tokens + s->last_stats.completion_tokens, ub, sizeof(ub));
    tui_fmt_tok(context_window_for(&s->cfg, s->provider, s->model), cb, sizeof(cb));
    snprintf(ctxs, sizeof(ctxs), "%s/%s", ub, cb);
    typedef struct { char txt[64]; int fg; } Seg;
    Seg rseg[16]; size_t nr = 0;
    if (s->last_stats.has_stats) {
        char tb[24], sp[32], cp[16];
        if (s->last_stats.ttft_ms >= 1000.0) snprintf(tb, sizeof(tb), "%.1fs", s->last_stats.ttft_ms / 1000.0);
        else snprintf(tb, sizeof(tb), "%llums", (unsigned long long)(s->last_stats.ttft_ms + 0.5));
        snprintf(sp, sizeof(sp), "%.0f tok/s", s->last_stats.decode_tok_s);
        snprintf(cp, sizeof(cp), "%.0f%%", s->last_stats.cache_hit_pct);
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
    snprintf(mpill, sizeof(mpill), " %s ", mode);
    for (size_t i = 0; mpill[i]; i++) mpill[i] = (char)toupper((unsigned char)mpill[i]);
    const char *dpill = " DASHBOARD ";
    int mpw = (int)strlen(mpill), dpw = (int)strlen(dpill), fixed_rw = mpw + 1 + dpw, seg_rw = 0; size_t rstart = 0;
    for (size_t i = 0; i < nr; i++) seg_rw += (int)tui_utf8_cols(rseg[i].txt, strlen(rseg[i].txt));
    while (seg_rw + fixed_rw + 18 > t->cols && rstart < nr) { seg_rw -= (int)tui_utf8_cols(rseg[rstart].txt, strlen(rseg[rstart].txt)); rstart++; }
    int rw = seg_rw + fixed_rw, used = (int)strlen(badge) + 1, max_tw = t->cols - rw - (int)strlen(badge) - (int)strlen(via) - 2;
    tui_b_mv(b, 1, 1); tui_b_fg(b, C_BG); tui_b_bg(b, C_GREEN); buf_puts(b, "\x1b[1m"); buf_puts(b, badge);
    tui_b_rst(b); tui_b_bg(b, C_BG_MAIN); buf_push_c(b, ' '); t->bar_model_x0 = t->bar_model_x1 = 0;
    if (max_tw >= 4) {
        int ms = used + 1; tui_b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m"); tui_b_clip(b, target, max_tw, &used);
        tui_b_rst(b); tui_b_bg(b, C_BG_MAIN); t->bar_model_x0 = ms; t->bar_model_x1 = used;
    }
    if (via[0]) { tui_b_fg(b, !strcmp(s->transport, "peerd") ? C_CYAN : !strcmp(s->transport, "ssh") ? C_MAGENTA : C_DARK5); tui_b_clip(b, via, t->cols - used - rw, &used); }
    int pad = t->cols - used - rw; if (pad > 0) { tui_b_spaces(b, pad); used += pad; }
    for (size_t i = rstart; i < nr; i++) { tui_b_fg(b, rseg[i].fg); tui_b_clip(b, rseg[i].txt, t->cols - used - fixed_rw, &used); }
    t->bar_mode_x0 = used + 1; tui_b_fg(b, C_BG); tui_b_bg(b, tui_mode_ci(mode)); buf_puts(b, "\x1b[1m"); buf_puts(b, mpill);
    tui_b_rst(b); tui_b_bg(b, C_BG_MAIN); used += mpw; t->bar_mode_x1 = used; buf_push_c(b, ' '); used++;
    bool dash_open = (t->modal.type == MODAL_PICKER && t->modal.dashboard); t->bar_dash_x0 = used + 1;
    tui_b_fg(b, dash_open ? C_BG : C_TEAL); tui_b_bg(b, dash_open ? C_TEAL : C_PBORDER);
    buf_puts(b, "\x1b[1m"); buf_puts(b, dpill); tui_b_rst(b); used += dpw; t->bar_dash_x1 = used; buf_puts(b, "\x1b[K");
}

static void render_welcome(TuiState *t, Buf *b, int y0, int y1) {
    int h = y1 - y0 + 1, bw = t->cols > 88 ? 88 : (t->cols < 36 ? t->cols : t->cols - 2);
    int lrows = t->ascii_only ? 5 : 6, bh = (lrows > 7 ? lrows : 7) + 4;
    if (bh > h - 1) bh = h - 1;
    if (bh < 5) return;
    int x = 1 + (t->cols - bw) / 2, y = y0 + (h > bh + 4 ? (h - bh - 4) / 3 : 0);
    draw_box(b, x, y, bw, bh, C_GUTTER, -1);
    int pad_y = (bh >= (lrows > 7 ? lrows : 7) + 4) ? 2 : 1;
    const char *const *lg = t->ascii_only ? TUI_LOGO_ASCII : TUI_LOGO;
    for (int i = 0; i < lrows && pad_y + i < bh - 1; i++)
        tui_b_line(b, y + pad_y + i, x + 3, i < 3 ? C_TEAL : C_BLUE1, false, lg[i], bw - 6);
    if (bw >= 54) {
        int ix = x + (t->ascii_only ? 19 : 23), mw = x + bw - 2 - ix;
        char mlbl[260], l1[512];
        tui_format_model_label(&t->s->cfg, t->s->provider, t->s->model, t->s->variant, mlbl, sizeof(mlbl));
        snprintf(l1, sizeof(l1), "%s \xc2\xb7 %.*s", mlbl, 240, t->cwd_disp);
        static const struct { const char *lbl, *key; } sc[4] = {
            {"New session", "ctrl+n"}, {"Resume session", "ctrl+r"}, {"Changelog", "/changelog"}, {"Quit", "ctrl+q"}
        };
        if (pad_y < bh - 1) {
            tui_b_mv(b, y + pad_y, ix); tui_b_fg(b, C_FG); buf_puts(b, "\x1b[1m"); tui_b_clip(b, BS_NAME, mw, NULL);
            tui_b_rst(b); tui_b_fg(b, C_DARK5); buf_puts(b, "  v"); tui_b_clip(b, BS_VERSION, mw - 6, NULL); tui_b_rst(b);
        }
        if (pad_y + 1 < bh - 1) tui_b_line(b, y + pad_y + 1, ix, C_DARK5, false, l1, mw);
        t->welcome_x0 = ix; t->welcome_x1 = ix + mw - 1;
        for (int i = 0; i < 4 && pad_y + 3 + i < bh - 1; i++) {
            int row_y = y + pad_y + 3 + i;
            t->welcome_y_sc[i] = row_y; tui_b_mv(b, row_y, ix); tui_b_fg(b, C_FG);
            char padlbl[32]; snprintf(padlbl, sizeof(padlbl), "%-18s", sc[i].lbl);
            int used = 0; tui_b_clip(b, padlbl, mw, &used);
            if (mw - used > 0) { tui_b_fg(b, C_DARK5); tui_b_clip(b, sc[i].key, mw - used, NULL); }
            tui_b_rst(b);
        }
    }
    int by = y + bh + 1;
    if (by > y1) return;
    tui_b_line(b, by++, x, C_DARK5, false, "Type a task, or /help for commands. Shift+Tab switches mode.", bw);
    if (t->s->cfg.show_tips && by <= y1) {
        tui_b_mv(b, by++, x); tui_b_fg(b, C_TEAL); buf_puts(b, "tip "); tui_b_fg(b, C_DARK5);
        tui_b_clip(b, "Shift+Tab mode \xc2\xb7 ! shell \xc2\xb7 Ctrl+O blocks \xc2\xb7 F3 dashboard \xc2\xb7 F1 shortcuts", bw - 4, NULL);
        tui_b_rst(b);
    }
    int avail = y1 - by + 1;
    if (avail <= 0) return;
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
    draw_box(b, x, y, mw, mh, bd, -1);
    t->modal_x0 = x; t->modal_x1 = x + mw - 1; t->modal_y0 = y; t->modal_y1 = y + mh - 1;
    tui_b_line(b, y + 1, x + 2, tfg, true, title, iw);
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
        if (m->app_detail[0] && r < y + mh - 5)
            tui_b_line(b, r++, x + 2, m->app_detail[0] == '+' ? C_GREEN : m->app_detail[0] == '-' ? C_RED : C_COMMENT, false, m->app_detail, iw);
        r++;
        if (m->app_confirm_always) {
            tui_b_line(b, r++, x + 2, C_YELLOW, true, "Allow always for this session? y/N", iw); t->modal_list_y0 = r;
            tui_b_line(b, r++, x + 2, !m->app_yes_sel ? C_TEAL : C_FG_DARK, false, !m->app_yes_sel ? "\xe2\x9d\xaf No, go back (n)" : "  No, go back (n)", iw);
            tui_b_line(b, r++, x + 2, m->app_yes_sel ? C_TEAL : C_FG_DARK, false, m->app_yes_sel ? "\xe2\x9d\xaf Yes, allow always (y)" : "  Yes, allow always (y)", iw);
            t->modal_list_y1 = r - 1;
        } else {
            const char *lbls[3] = {"Allow once (y)", "Allow always for this session (a)", "Deny (n)"};
            int nopt = m->app_remember ? 3 : 2; t->modal_list_y0 = r;
            for (int i = 0; i < nopt && r < y + mh - 2; i++) {
                bool sel = (i == m->app_sel); char opt[64];
                snprintf(opt, sizeof(opt), "%s%s", sel ? "\xe2\x9d\xaf " : "  ", (!m->app_remember && i == 1) ? lbls[2] : lbls[i]);
                tui_b_line(b, r++, x + 2, sel ? C_TEAL : C_FG_DARK, sel, opt, iw);
            }
            t->modal_list_y1 = r - 1;
        }
        if (m->app_note[0] && r < y + mh - 1) tui_b_line(b, r++, x + 2, C_YELLOW, false, m->app_note, iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->app_confirm_always ? "y/n \xc2\xb7 Up/Down + Enter \xc2\xb7 Esc back" : "y (once) / a (always) / n (deny) \xc2\xb7 Up/Down + Enter \xc2\xb7 Esc deny", iw);
    } else if (m->type == MODAL_PICKER) {
        size_t *filt = m->n_items ? (size_t *)malloc(m->n_items * sizeof(size_t)) : NULL;
        size_t nf = filt ? tui_picker_filtered_indices(m, filt, m->n_items) : 0;
        if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
        int max_mh = ah > 24 ? 24 : ah, want = (int)(nf ? nf : 1) + 4 + (m->body[0] ? 1 : 0) + (m->searchable ? 1 : 0);
        int mh = (m->dashboard && !t->screen_minimal) ? ah : (want < 7 ? 7 : (want > max_mh ? max_mh : want));
        if (mh > ah) mh = ah;
        int y = y0 + (ah - mh) / 2, r = y + 2;
        modal_open_box(t, b, x, y, mw, mh, C_PB_ACT, C_TEAL, m->title, iw);
        if (m->body[0] && r + 3 < y + mh) tui_b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        if (m->searchable && r + 2 < y + mh) {
            char cnt[48]; snprintf(cnt, sizeof(cnt), " (%zu/%zu)", nf, m->n_items);
            int cl = (int)strlen(cnt), qmax = iw - 10 - cl;
            tui_b_mv(b, r, x + 2); tui_b_fg(b, C_TEAL); buf_puts(b, "Search: ");
            if (m->input.len > 0 && m->input.data) { tui_b_fg(b, C_FG); tui_b_clip(b, m->input.data, qmax > 1 ? qmax : 1, NULL); }
            else { tui_b_fg(b, C_COMMENT); tui_b_clip(b, "type to filter...", qmax > 1 ? qmax : 1, NULL); }
            tui_b_bg(b, C_FG_DARK); buf_push_c(b, ' '); tui_b_rst(b);
            if (iw - cl > 10) tui_b_line(b, r, x + 2 + iw - cl, C_DARK5, false, cnt, cl);
            r++;
        }
        int mit = (y + mh - 2) - r; if (mit < 1) mit = 1;
        if (nf == 0 && m->searchable && m->input.len > 0 && r < y + mh - 2) {
            char msg[256];
            if (m->act == ACT_MODEL) snprintf(msg, sizeof(msg), "No matches \xe2\x80\x94 press Enter to use \"%s\"", m->input.data);
            else snprintf(msg, sizeof(msg), "No matches for \"%s\"", m->input.data);
            tui_b_line(b, r++, x + 2, C_YELLOW, false, msg, iw);
        } else if (nf > 0) {
            size_t st = (m->pick_idx > (size_t)mit / 2) ? m->pick_idx - (size_t)mit / 2 : 0;
            if (nf > (size_t)mit && st + (size_t)mit > nf) st = nf - (size_t)mit;
            int lw = iw > 56 ? 38 : iw / 2; if (lw < 14) lw = 14;
            t->modal_vis_start = st; t->modal_list_y0 = r;
            for (size_t fi = st; fi < nf && r < y + mh - 2; fi++) {
                PickItem *it = &m->items[filt[fi]]; bool sel = (fi == m->pick_idx);
                if (sel) tui_b_row_hl(b, r, x + 1, mw - 2, C_BG_HL);
                tui_b_mv(b, r, x + 2); if (sel) tui_b_bg(b, C_BG_HL);
                tui_b_fg(b, sel ? C_TEAL : C_DARK5); buf_puts(b, sel ? "\xe2\x9d\xaf " : "  ");
                tui_b_fg(b, sel ? C_TEAL : C_FG); if (sel) buf_puts(b, "\x1b[1m");
                int used = 2; char lpad[128]; snprintf(lpad, sizeof(lpad), "%-*s", lw, it->label ? it->label : "");
                tui_b_clip(b, lpad, iw - used, &used);
                if (it->hint && it->hint[0] && iw - used > 2) {
                    if (sel) { tui_b_rst(b); tui_b_bg(b, C_BG_HL); }
                    tui_b_fg(b, sel ? C_FG_DARK : C_COMMENT); buf_push_c(b, ' '); used++;
                    tui_b_clip(b, it->hint, iw - used, &used);
                }
                tui_b_rst(b); r++;
            }
            t->modal_list_y1 = r - 1; t->modal_vis_count = (r > t->modal_list_y0) ? (size_t)(r - t->modal_list_y0) : 0;
        }
        free(filt);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->searchable ? "Type to filter \xc2\xb7 Up/Down \xc2\xb7 Enter/click select \xc2\xb7 Esc clear/close" : "Up/Down \xc2\xb7 PgUp/PgDn \xc2\xb7 Enter/click select \xc2\xb7 Esc close", iw);
    } else if (m->type == MODAL_TEXT) {
        int mh = ah > 8 ? ah - 1 : ah, y = y0 + (ah - mh) / 2, ih = mh - 4; if (ih < 1) ih = 1;
        size_t mo = m->n_tlines > (size_t)ih ? m->n_tlines - (size_t)ih : 0; if (m->text_off > mo) m->text_off = mo;
        modal_open_box(t, b, x, y, mw, mh, C_GUTTER, C_TEAL, m->title, iw);
        for (int i = 0; i < ih && m->text_off + (size_t)i < m->n_tlines; i++)
            tui_b_line(b, y + 2 + i, x + 2, C_FG, false, m->tlines[m->text_off + (size_t)i], iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->n_tlines > (size_t)ih ? "Up/Down PgUp/PgDn wheel scroll \xc2\xb7 Esc/q close" : "Esc/q close", iw);
    } else if (m->type == MODAL_INPUT) {
        int mh = ah < 8 ? ah : 8, y = y0 + (ah - mh) / 2, r = y + 2;
        modal_open_box(t, b, x, y, mw, mh, C_TEAL, C_TEAL, m->title, iw);
        if (m->body[0]) tui_b_line(b, r++, x + 2, C_FG_DARK, false, m->body, iw);
        tui_b_mv(b, r++, x + 2); tui_b_fg(b, C_TEAL); buf_puts(b, "\xe2\x80\xba "); tui_b_fg(b, C_FG);
        if (m->secret) { size_t n = m->input.len > 48 ? 48 : m->input.len; for (size_t k = 0; k < n; k++) buf_puts(b, "\xe2\x80\xa2"); }
        else if (m->input.data) tui_b_clip(b, m->input.data, iw - 4, NULL);
        tui_b_bg(b, C_FG_DARK); buf_push_c(b, ' '); tui_b_rst(b);
        if (m->err[0] && r < y + mh - 2) tui_b_line(b, r++, x + 2, C_RED, false, m->err, iw);
        tui_b_line(b, y + mh - 2, x + 2, C_DARK3, false, m->hint[0] ? m->hint : "Enter submit \xc2\xb7 Esc cancel", iw);
    }
}

static void append_sanitized_preview(Buf *out, const char *s, int mc) {
    if (!s || mc <= 0) return;
    size_t len = strlen(s); int u = 0;
    for (size_t i = 0; i < len && u < mc; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '\n' || c == '\r' || c == '\t') { buf_push_c(out, ' '); u++; i++; }
        else if (c < 0x20) i++;
        else { size_t nx = tui_utf8_next(s, len, i); buf_push(out, s + i, nx - i); u++; i = nx; }
    }
}

static void render_queue_bar(TuiState *t, Buf *b, int queue_y, size_t nshow) {
    if (nshow == 0) return;
    int extra = t->n_queue > MAX_QUEUE_VIS ? 1 : 0;
    t->queue_y0 = queue_y; t->queue_y1 = queue_y + (int)nshow + extra - 1; t->n_queue_vis = nshow;
    int edit_x0 = t->cols - 15; bool show_btns = edit_x0 >= 12;
    for (size_t qi = 0; qi < nshow; qi++) {
        int ry = queue_y + (int)qi; char pfx[24]; snprintf(pfx, sizeof(pfx), "  \xe2\x97\xb7 Q%zu: ", qi + 1);
        tui_b_mv(b, ry, 1); tui_b_fg(b, C_YELLOW); buf_puts(b, pfx);
        int pc = (int)tui_utf8_cols(pfx, strlen(pfx)), mp = show_btns ? (edit_x0 - pc - 2) : (t->cols - pc - 1);
        if (mp > 0 && t->queue[qi]) { tui_b_fg(b, C_FG_DARK); append_sanitized_preview(b, t->queue[qi], mp); }
        if (show_btns) {
            tui_b_mv(b, ry, edit_x0); tui_b_fg(b, C_TEAL); buf_puts(b, "\x1b[1m[Edit]"); tui_b_rst(b);
            buf_push_c(b, ' '); tui_b_fg(b, C_RED); buf_puts(b, "[Cancel]");
            t->queue_vis_idx[qi] = qi;
            t->queue_edit_x0[qi] = edit_x0; t->queue_edit_x1[qi] = edit_x0 + 5;
            t->queue_cancel_x0[qi] = edit_x0 + 7; t->queue_cancel_x1[qi] = edit_x0 + 14;
        }
        tui_b_rst(b);
    }
    if (extra) {
        tui_b_mv(b, queue_y + (int)nshow, 1); tui_b_fg(b, C_DARK5);
        buf_printf(b, "  \xe2\x97\xb7 +%zu more queued (/queue)", t->n_queue - nshow); tui_b_rst(b);
    }
}

static void render_dropdown(TuiState *t, Buf *b, int drop_y, int drop_h) {
    t->drop_y0 = drop_y; t->drop_y1 = drop_y + drop_h - 1;
    tui_draw_box_titled(b, 1, drop_y, t->cols, drop_h, C_PBORDER, -1, t->drop_title, C_TEAL);
    size_t maxs = (size_t)(drop_h - 2), st = t->drop_idx > maxs / 2 ? t->drop_idx - maxs / 2 : 0;
    if (t->n_drop > maxs && st + maxs > t->n_drop) st = t->n_drop - maxs;
    t->drop_vis_start = st;
    int iw = t->cols - 4, lw = t->drop_wide ? (iw > 72 ? 42 : iw / 2) : 20; if (lw < 12) lw = 12;
    size_t drawn = 0;
    for (size_t i = 0; i < maxs && st + i < t->n_drop; i++) {
        bool act = (st + i == t->drop_idx); int ry = drop_y + 1 + (int)i;
        if (act) tui_b_row_hl(b, ry, 2, t->cols - 2, C_BG_HL);
        tui_b_mv(b, ry, 3); if (act) tui_b_bg(b, C_BG_HL);
        tui_b_fg(b, act ? C_TEAL : C_DARK5); buf_puts(b, act ? "\xe2\x9d\xaf " : "  ");
        tui_b_fg(b, C_YELLOW); if (act) buf_puts(b, "\x1b[1m");
        int used = 2; char lpad[128]; snprintf(lpad, sizeof(lpad), "%-*s", lw, t->drop[st + i].left);
        tui_b_clip(b, lpad, iw - used, &used);
        if (t->drop[st + i].right && t->drop[st + i].right[0] && iw - used > 2) {
            if (act) { tui_b_rst(b); tui_b_bg(b, C_BG_HL); }
            tui_b_fg(b, act ? C_FG : C_COMMENT); buf_push_c(b, ' '); used++;
            tui_b_clip(b, t->drop[st + i].right, iw - used, &used);
        }
        tui_b_rst(b); drawn++;
    }
    t->drop_vis_count = drawn;
}

static void render_footer(TuiState *t, Buf *b, int footer_y) {
    tui_b_mv(b, footer_y, 1);
    if (t->toast[0] && now_ms() < t->toast_until_ms) { tui_b_line(b, footer_y, 2, C_YELLOW, false, t->toast, t->cols - 2); return; }
    t->toast[0] = '\0';
    typedef struct { const char *k, *d; int act; } FHint;
    static const FHint FH_CHAT[] = {
        {"Up/Down","select",FA_PREV_ENT},{"Enter","fold",FA_TOGGLE_ENT},{"Ctrl+O","expand all",FA_EXPAND_ALL},
        {"Tab","prompt",FA_PROMPT},{"Shift+Tab","mode",FA_MODE},{"F1","shortcuts",FA_HELP},{"Ctrl+E","thinking",0}
    };
    static const FHint FH_PROMPT[] = {
        {"Enter","send",FA_SUBMIT},{"/","commands",FA_CMD},{"Shift+Tab","mode",FA_MODE},{"Ctrl+O","blocks",FA_EXPAND_ALL},
        {"Tab","chat",FA_CHAT},{"F3","dashboard",FA_DASH},{"F1","shortcuts",FA_HELP},{"Ctrl+E","thinking",0}
    };
    FHint items[10]; size_t nfh = 0;
    const FHint *src = (t->focus == 1) ? FH_CHAT : FH_PROMPT;
    size_t nsrc = (t->focus == 1) ? 7 : 8;
    for (size_t i = 0; i < nsrc && nfh < 10; i++) {
        if (t->n_subagents > 0 && i == (t->focus == 1 ? 1 : 2)) {
            items[nfh++] = (FHint){"Click subagent / Enter / Ctrl+G", "open subagent", FA_SUBAGENT};
            if (t->focus == 1 && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries && t->entries[t->sel_entry].kind == ENT_SUBAGENT) continue;
        }
        items[nfh++] = src[i];
    }
    int used = 1; buf_push_c(b, ' ');
    for (size_t i = 0; i < nfh && used + 4 < t->cols; i++) {
        const char *fk = items[i].k, *fd = items[i].d;
        if (items[i].act == FA_SUBMIT && t->busy) fd = "queue";
        if (i > 0) { tui_b_fg(b, C_GUTTER); tui_b_clip(b, " \xe2\x94\x82 ", t->cols - 1 - used, &used); }
        int x0 = used + 1;
        tui_b_fg(b, items[i].act == FA_SUBAGENT ? C_TEAL : C_FG_DARK); tui_b_clip(b, fk, t->cols - 1 - used, &used);
        tui_b_fg(b, C_COMMENT); tui_b_clip(b, ":", t->cols - 1 - used, &used);
        tui_b_clip(b, fd, t->cols - 1 - used, &used);
        t->footer_x0[i] = x0; t->footer_x1[i] = used; t->footer_act[i] = items[i].act; t->n_footer_hints = i + 1;
    }
    if (t->busy && used + 12 < t->cols) {
        tui_b_fg(b, C_GUTTER); tui_b_clip(b, " \xe2\x94\x82 ", t->cols - 1 - used, &used);
        tui_b_fg(b, C_FG_DARK); tui_b_clip(b, "Ctrl+B", t->cols - 1 - used, &used);
        tui_b_fg(b, C_COMMENT); tui_b_clip(b, ":bg", t->cols - 1 - used, &used);
    }
    if (t->branch[0] && used + (int)strlen(t->branch) + 6 < t->cols) { tui_b_fg(b, C_MAGENTA); buf_printf(b, "  [%s]", t->branch); }
    tui_b_rst(b);
}

void tui_render_ui(TuiState *t) {
    tui_reset_hitboxes(t);
    Buf *b = &t->out_buf; buf_clear(b); buf_puts(b, "\x1b[?2026h");
    for (int r = 1; r <= t->rows; r++) { tui_b_mv(b, r, 1); tui_b_rst(b); buf_puts(b, "\x1b[K"); }
    if (t->modal.type == MODAL_SUBAGENT) {
        tui_render_subagent_modal(t, b);
        buf_puts(b, "\x1b[?2026l"); tui_write_all(STDOUT_FILENO, b->data, b->len);
        return;
    }
    render_status_bar(t, b);

    int pw = tui_prompt_width(t); const char *pin = t->prompt.data ? t->prompt.data : ""; size_t plen = t->prompt.len;
    PromptLayout pl; tui_build_prompt_layout(pin, plen, t->cursor, pw, &pl);
    int pmax = t->rows / 3; pmax = pmax < 3 ? 3 : pmax > 8 ? 8 : pmax;
    int vis_p = (int)pl.n_rows < pmax ? (int)pl.n_rows : pmax, prompt_h = vis_p + 2;
    int drop_h = (t->modal.type == MODAL_NONE && t->n_drop > 0) ? ((t->n_drop > 8 ? 8 : (int)t->n_drop) + 2) : 0;
    int busy_h = t->busy ? 1 : 0, attach_h = t->n_pending_imgs > 0 ? 1 : 0;
    size_t nshow = t->n_queue > MAX_QUEUE_VIS ? MAX_QUEUE_VIS : t->n_queue;
    int queue_h = t->n_queue > 0 ? ((int)nshow + (t->n_queue > MAX_QUEUE_VIS ? 1 : 0)) : 0;
    int footer_y = t->rows, prompt_y = footer_y - prompt_h, attach_y = prompt_y - attach_h;
    int queue_y = attach_y - queue_h, busy_y = queue_y - busy_h, drop_y = busy_y - drop_h, body_y0 = 2, body_y1 = drop_y - 1;
    if (body_y1 < body_y0) body_y1 = body_y0;
    t->chat_y0 = body_y0; t->chat_y1 = body_y1;

    bool has_chat = false;
    for (size_t i = 0; i < t->n_entries; i++) if (t->entries[i].kind != ENT_NOTICE) { has_chat = true; break; }
    if (!has_chat) render_welcome(t, b, body_y0, body_y1);
    else {
        TuiRLines cl = {0}; tui_build_transcript(t, t->cols - 1, &cl); t->total_chat_lines = cl.len;
        size_t bh = (size_t)(body_y1 - body_y0 + 1), max_sc = cl.len > bh ? cl.len - bh : 0;
        if (t->scroll_from_bottom > max_sc) t->scroll_from_bottom = max_sc;
        size_t end = cl.len - t->scroll_from_bottom, start = end > bh ? end - bh : 0;
        for (size_t i = start; i < end; i++) tui_render_md_line(b, body_y0 + (int)(i - start), 1, t->cols, &cl.lines[i]);
        tui_rlines_free(&cl);
    }

    if (drop_h > 0) render_dropdown(t, b, drop_y, drop_h);
    if (busy_h > 0) {
        char db[24], bbuf[192]; tui_fmt_dur(now_ms() - t->turn_start_ms, db, sizeof(db));
        tui_b_mv(b, busy_y, 1); int bused = 0;
        tui_b_fg(b, C_COMMENT); tui_b_clip(b, " \xe2\x86\xb3 ", t->cols - bused, &bused);
        tui_b_fg(b, C_MAGENTA); snprintf(bbuf, sizeof(bbuf), "%s ", TUI_SPIN[t->tick % 10]); tui_b_clip(b, bbuf, t->cols - bused, &bused);
        tui_b_fg(b, C_FG_DARK); tui_b_clip(b, "Working ", t->cols - bused, &bused);
        tui_b_fg(b, C_COMMENT); tui_b_clip(b, db, t->cols - bused, &bused);
        if (t->s->last_stats.has_stats && t->s->last_stats.decode_tok_s > 0.0) {
            tui_b_fg(b, C_TEAL); snprintf(bbuf, sizeof(bbuf), " \xc2\xb7 %.0f tok/s", t->s->last_stats.decode_tok_s);
            tui_b_clip(b, bbuf, t->cols - bused, &bused);
        }
        size_t nbg = t->s->tctx.bg_jobs ? bg_active_count(t->s->tctx.bg_jobs) : 0;
        if (nbg > 0) { tui_b_fg(b, C_CYAN); snprintf(bbuf, sizeof(bbuf), " \xc2\xb7 %zu bg", nbg); tui_b_clip(b, bbuf, t->cols - bused, &bused); }
        tui_b_fg(b, C_DARK3); tui_b_clip(b, " \xc2\xb7 Ctrl+B:bg \xc2\xb7 Ctrl+C/X:stop", t->cols - bused, &bused); tui_b_rst(b);
    }
    if (queue_h > 0) render_queue_bar(t, b, queue_y, nshow);
    if (attach_h > 0) {
        size_t ni = 0, np = 0; char noun[64], abuf[80];
        tui_count_attach_kinds(t->pending_imgs, t->n_pending_imgs, &ni, &np);
        tui_format_attach_noun(ni, np, false, noun, sizeof(noun));
        snprintf(abuf, sizeof(abuf), "%s%s attached", t->n_pending_imgs == 1 ? "1 " : "", noun);
        const char *tag = (np > 0 && ni == 0) ? "  [pdf] " : (ni > 0 && np == 0) ? "  [img] " : "  [att] ";
        t->attach_y = attach_y; tui_b_mv(b, attach_y, 1); tui_b_fg(b, C_TEAL); buf_puts(b, tag);
        tui_b_fg(b, C_FG_DARK); buf_puts(b, abuf);
        int clr_start = 8 + (int)strlen(abuf) + 3 + 1;
        tui_b_fg(b, C_DARK3); buf_puts(b, "   /image clear"); tui_b_rst(b);
        t->attach_clr_x0 = clr_start; t->attach_clr_x1 = clr_start + 12 - 1;
    }

    bool p_act = (t->modal.type == MODAL_NONE && t->focus == 0 && !t->busy);
    t->prompt_y0 = prompt_y; t->prompt_y1 = prompt_y + prompt_h - 1;
    char etag[48] = "";
    if (t->editing_queue_idx >= 0) snprintf(etag, sizeof(etag), " [editing queued #%lld] ", (long long)(t->editing_queue_idx + 1));
    tui_draw_box_titled(b, 1, prompt_y, t->cols, prompt_h, p_act ? C_PB_ACT : C_PBORDER, -1, etag[0] ? etag : NULL, C_YELLOW);
    size_t max_ps = pl.n_rows > (size_t)vis_p ? pl.n_rows - (size_t)vis_p : 0;
    if (t->prompt_scroll > max_ps) t->prompt_scroll = max_ps;
    if (pl.crow < t->prompt_scroll) t->prompt_scroll = pl.crow;
    if (pl.crow >= t->prompt_scroll + (size_t)vis_p) t->prompt_scroll = pl.crow - (size_t)vis_p + 1;
    size_t skip = t->prompt_scroll;
    for (int i = 0; i < vis_p && skip + (size_t)i < pl.n_rows; i++) {
        size_t idx = skip + (size_t)i; tui_b_mv(b, prompt_y + 1 + i, 2);
        tui_b_fg(b, p_act ? C_TEAL : C_DARK3); buf_puts(b, "\x1b[1m"); buf_puts(b, idx == 0 ? " \xe2\x9d\xaf " : "   "); tui_b_rst(b);
        tui_b_fg(b, (t->modal.type == MODAL_NONE && t->focus == 0) ? C_FG : C_FG_DARK);
        const PromptRow *pr = &pl.rows[idx];
        if (pr->end_b > pr->start_b) buf_push(b, pin + pr->start_b, pr->end_b - pr->start_b);
        tui_b_rst(b);
    }

    char mlbl[260], p_tps[48] = "", p_left[280], p_eff[48], p_mode[32];
    if (t->s->avg_tok_s > 0.0) snprintf(p_tps, sizeof(p_tps), " %.0f tok/s", t->s->avg_tok_s);
    tui_format_model_label(&t->s->cfg, t->s->provider, t->s->model, t->s->variant, mlbl, sizeof(mlbl));
    snprintf(p_left, sizeof(p_left), " %s ", mlbl);
    snprintf(p_eff, sizeof(p_eff), "(%s) ", t->s->effort[0] ? t->s->effort : "default");
    const char *mname = mode_id_name(t->s->tctx.mode); snprintf(p_mode, sizeof(p_mode), "%s ", mname);
    int tps_c = p_tps[0] ? (int)tui_utf8_cols(p_tps, strlen(p_tps)) : 0;
    int base_c = (int)tui_utf8_cols(p_left, strlen(p_left)) + (int)tui_utf8_cols(p_eff, strlen(p_eff)) + (int)tui_utf8_cols(p_mode, strlen(p_mode));
    bool show_tps = (p_tps[0] && tps_c + base_c + 4 < t->cols); int ptc = base_c + (show_tps ? tps_c : 0);
    if (ptc + 4 < t->cols) {
        tui_b_mv(b, prompt_y + prompt_h - 1, t->cols - ptc - 2);
        if (show_tps) { tui_b_fg(b, C_FG_DARK); buf_puts(b, p_tps); }
        tui_b_fg(b, C_TEAL); buf_puts(b, p_left); tui_b_fg(b, C_COMMENT); buf_puts(b, p_eff);
        tui_b_fg(b, tui_mode_ci(mname)); buf_puts(b, p_mode); tui_b_rst(b);
    }
    if (t->modal.type == MODAL_NONE && t->focus == 0 && pl.crow >= skip && pl.crow < skip + (size_t)vis_p && 5 + pl.ccol < t->cols - 1) {
        tui_b_mv(b, prompt_y + 1 + (int)(pl.crow - skip), 5 + pl.ccol); tui_b_fg(b, C_BG); tui_b_bg(b, C_FG_DARK);
        if (t->cursor < plen && pin[t->cursor] != '\n') buf_push(b, pin + t->cursor, tui_utf8_next(pin, plen, t->cursor) - t->cursor);
        else buf_push_c(b, ' ');
        tui_b_rst(b);
    }
    tui_prompt_layout_free(&pl);
    render_footer(t, b, footer_y);
    if (t->modal.type != MODAL_NONE) render_modal(t, b, body_y0, body_y1);
    buf_puts(b, "\x1b[?2026l"); tui_write_all(STDOUT_FILENO, b->data, b->len);
}
