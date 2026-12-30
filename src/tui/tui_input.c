#include "bs_agent.h"

void tui_prompt_ins(Buf *p, size_t *cur, const char *s, size_t n) {
    if (*cur > p->len) *cur = p->len;
    buf_reserve(p, n);
    if (*cur < p->len) memmove(p->data + *cur + n, p->data + *cur, p->len - *cur);
    memcpy(p->data + *cur, s, n);
    p->len += n; p->data[p->len] = '\0'; *cur += n;
}

void tui_prompt_del(Buf *p, size_t from, size_t to, size_t *cur) {
    if (from < to && to <= p->len) {
        memmove(p->data + from, p->data + to, p->len - to + 1);
        p->len -= (to - from); *cur = from;
    }
}

size_t tui_word_left_pos(const char *s, size_t cur) {
    size_t c = cur;
    while (c > 0 && isspace((unsigned char)s[c - 1])) c--;
    while (c > 0 && !isspace((unsigned char)s[c - 1])) c--;
    return c;
}
static size_t word_right_pos(const char *s, size_t len, size_t cur) {
    size_t c = cur;
    while (c < len && isspace((unsigned char)s[c])) c++;
    while (c < len && !isspace((unsigned char)s[c])) c++;
    return c;
}

static bool psel_delete(TuiState *t) {
    size_t lo = 0, hi = 0;
    if (!tui_psel_bounds(t, &lo, &hi)) { t->psel_anchor = -1; return false; }
    tui_prompt_del(&t->prompt, lo, hi, &t->cursor); t->psel_anchor = -1; return true;
}

static bool psel_copy(TuiState *t) {
    size_t lo = 0, hi = 0;
    if (!tui_psel_bounds(t, &lo, &hi) || !t->prompt.data) return false;
    tui_copy_to_clipboard(t->prompt.data + lo, hi - lo);
    char msg[48]; snprintf(msg, sizeof(msg), "copied %zu chars", tui_utf8_cols(t->prompt.data + lo, hi - lo));
    tui_set_toast(t, msg); return true;
}

static bool chat_has_entries(const TuiState *t) { for (size_t i = 0; i < t->n_entries; i++) if (t->entries[i].kind != ENT_NOTICE) return true; return false; }

static size_t prompt_pos_at_xy(TuiState *t, int mx, int my) {
    if (t->prompt_y0 <= 0 || t->prompt_y1 < t->prompt_y0 + 2) return t->cursor;
    const char *pin = t->prompt.data ? t->prompt.data : "";
    PromptLayout pl; tui_build_prompt_layout(pin, t->prompt.len, t->cursor, tui_prompt_width(t), &pl);
    size_t vis = (size_t)(t->prompt_y1 - t->prompt_y0 - 1), max_ps = pl.n_rows > vis ? pl.n_rows - vis : 0;
    if (t->prompt_scroll > max_ps) t->prompt_scroll = max_ps;
    int ry = my < t->prompt_y0 + 1 ? t->prompt_y0 + 1 : (my > t->prompt_y1 - 1 ? t->prompt_y1 - 1 : my);
    size_t pos = tui_prompt_byte_at_row_col(pin, &pl, t->prompt_scroll + (size_t)(ry - (t->prompt_y0 + 1)), mx > 5 ? mx - 5 : 0);
    tui_prompt_layout_free(&pl); return pos;
}

static bool move_prompt_vert(TuiState *t, bool up) {
    const char *pin = t->prompt.data ? t->prompt.data : "";
    PromptLayout pl; tui_build_prompt_layout(pin, t->prompt.len, t->cursor, tui_prompt_width(t), &pl);
    bool moved = (up && pl.crow > 0) || (!up && pl.crow + 1 < pl.n_rows);
    if (moved) {
        if (t->desired_col < 0) t->desired_col = pl.ccol;
        t->cursor = tui_prompt_byte_at_row_col(pin, &pl, up ? pl.crow - 1 : pl.crow + 1, t->desired_col);
    }
    tui_prompt_layout_free(&pl); return moved;
}

static void stash_prompt(TuiState *t) {
    buf_clear(&t->stash); buf_puts(&t->stash, t->prompt.data);
    buf_clear(&t->prompt); t->cursor = 0; t->prompt_scroll = 0; tui_rebuild_dropdown(t);
}

void tui_submit_prompt(TuiState *t) {
    const char *raw = t->prompt.data ? t->prompt.data : "";
    char *tr = bs_strdup(raw);
    trim_ascii(tr);
    if (!*tr && t->n_pending_imgs == 0) { free(tr); return; }
    if (*tr) {
        t->history = (char **)realloc(t->history, (t->n_history + 1) * sizeof(char *));
        t->history[t->n_history++] = bs_strdup(raw);
    }
    t->hist_idx = -1; t->desired_col = -1; t->prompt_scroll = 0; t->psel_anchor = -1;
    buf_clear(&t->hist_draft); buf_clear(&t->prompt); t->cursor = 0;
    tui_rebuild_dropdown(t);

    if (tr[0] == '!') {
        t->editing_queue_idx = -1;
        const char *sh = tr + 1; while (*sh == ' ') sh++;
        if (*sh) {
            Buf out, hdr; buf_init(&out); buf_init(&hdr); int ec = 0;
            run_sandboxed_cmd(sh, t->s->tctx.cwd, SANDBOX_DANGER_FULL_ACCESS, true, &t->s->tctx.hidden, 30000, t->cancel_ptr, &out, &ec);
            buf_printf(&hdr, "$ %s (exit %d)", sh, ec);
            tui_open_text_modal(t, hdr.data, out.data ? out.data : "");
            buf_free(&hdr); buf_free(&out);
        }
        free(tr); return;
    }
    bool is_slash_cmd = false;
    if (tr[0] == '/') {
        const char *sp = strpbrk(tr, " \t\n");
        size_t tl = sp ? (size_t)(sp - tr) : strlen(tr);
        if (tl > 1 && memchr(tr + 1, '/', tl - 1) == NULL) is_slash_cmd = true;
    } else if (!strcmp(tr, "-m") || !strncmp(tr, "-m ", 3) || !strncmp(tr, "-m\t", 3)) is_slash_cmd = true;
    if (is_slash_cmd) { t->editing_queue_idx = -1; tui_exec_slash_command(t, tr); free(tr); return; }

    Buf clean; buf_init(&clean);
    ImageAttachment *imgs = t->pending_imgs; size_t ni = t->n_pending_imgs;
    t->pending_imgs = NULL; t->n_pending_imgs = 0;
    tui_extract_prompt_images(t, tr, &clean, &imgs, &ni);
    const char *ptxt = clean.data ? clean.data : "";
    if (!*ptxt && ni == 0) { t->editing_queue_idx = -1; buf_free(&clean); free(tr); return; }
    int64_t eidx = t->editing_queue_idx; t->editing_queue_idx = -1;
    if (t->busy) {
        if (*ptxt) {
            if (eidx >= 0) { size_t ins = (size_t)eidx > t->n_queue ? t->n_queue : (size_t)eidx; tui_queue_insert(t, ins, ptxt); tui_set_toast(t, "updated queued prompt"); }
            else { tui_queue_push(t, ptxt); tui_set_toast(t, "queued prompt"); }
            for (size_t i = 0; i < ni; i++) image_attachment_free(&imgs[i]);
            free(imgs);
        } else { t->pending_imgs = imgs; t->n_pending_imgs = ni; tui_set_toast(t, "wait for turn to send image"); }
    } else tui_start_turn(t, ptxt, imgs, ni);
    buf_free(&clean); free(tr);
}

static void activate_selected_dropdown(TuiState *t) {
    if (!t->n_drop) return;
    t->psel_anchor = -1;
    if (t->drop_kind == DROP_ARG) {
        char cmd_line[512]; snprintf(cmd_line, sizeof(cmd_line), "%s %s%s", t->drop_cmd, t->drop_flags, t->drop[t->drop_idx].value);
        if (t->prompt.data && t->prompt.len) {
            t->history = (char **)realloc(t->history, (t->n_history + 1) * sizeof(char *));
            t->history[t->n_history++] = bs_strdup(t->prompt.data);
        }
        t->hist_idx = -1; t->desired_col = -1; t->prompt_scroll = 0;
        buf_clear(&t->hist_draft); buf_clear(&t->prompt); t->cursor = 0;
        tui_rebuild_dropdown(t); tui_exec_slash_command(t, cmd_line);
    } else if (t->drop_kind == DROP_CMD) {
        const char *sel = t->drop[t->drop_idx].left;
        if (t->prompt.data && !strcmp(sel, t->prompt.data)) tui_submit_prompt(t);
        else {
            buf_clear(&t->prompt); t->cursor = 0;
            tui_prompt_ins(&t->prompt, &t->cursor, sel, strlen(sel));
            if (tui_cmd_has_opts(sel)) tui_prompt_ins(&t->prompt, &t->cursor, " ", 1);
            t->desired_col = -1; tui_rebuild_dropdown(t);
        }
    }
}

static void chat_single_click(TuiState *t, int mx, int my) {
    (void)mx;
    if (t->chat_y0 <= 0 || my < t->chat_y0 || my > t->chat_y1 || !t->n_entries) return;
    int li = (int)t->chat_vis_start + (my - t->chat_y0);
    for (size_t i = 0; i < t->n_spans; i++) {
        if (li >= t->spans[i].start_line && li < t->spans[i].end_line && t->spans[i].entry_idx >= 0 && (size_t)t->spans[i].entry_idx < t->n_entries) {
            t->sel_entry = t->spans[i].entry_idx; t->focus = 1;
            Entry *se = &t->entries[t->sel_entry];
            if (se->kind == ENT_SUBAGENT && se->subagent_idx >= 0) tui_subagent_open_modal(t, se->subagent_idx);
            else if (t->spans[i].toggleable) se->expanded = !se->expanded;
            break;
        }
    }
}

static void handle_mouse_click(TuiState *t, int mx, int my) {
    t->drag_kind = 0; t->drag_moved = false; t->csel_active = false;
    if (!(t->prompt_y0 > 0 && my >= t->prompt_y0 && my <= t->prompt_y1)) t->psel_anchor = -1;
    if (t->modal.type == MODAL_SUBAGENT) { tui_subagent_handle_click(t, mx, my); return; }
    if (my == 1) {
        if (t->bar_dash_x0 > 0 && mx >= t->bar_dash_x0 && mx <= t->bar_dash_x1) { if (t->modal.type != MODAL_APPROVAL) tui_toggle_dashboard(t); return; }
        if (t->modal.type == MODAL_NONE) {
            if (t->bar_harness_x0 > 0 && mx >= t->bar_harness_x0 && mx <= t->bar_harness_x1) tui_exec_slash_command(t, "/harness");
            else if (t->bar_mode_x0 > 0 && mx >= t->bar_mode_x0 && mx <= t->bar_mode_x1) tui_cycle_mode(t);
            else if (t->bar_model_x0 > 0 && mx >= t->bar_model_x0 && mx <= t->bar_model_x1) tui_exec_slash_command(t, "/model");
        }
        return;
    }
    if (t->modal.type != MODAL_NONE) {
        if (t->modal.type == MODAL_PICKER && t->modal.dashboard) {
            if (t->prompt_y0 > 0 && my >= t->prompt_y0 && my <= t->prompt_y1) {
                t->modal.filter_focus = false; t->focus = 0; t->desired_col = -1;
                if (my >= t->prompt_y0 + 1 && my <= t->prompt_y1 - 1) { t->cursor = prompt_pos_at_xy(t, mx, my); t->psel_anchor = (ssize_t)t->cursor; t->drag_kind = 1; t->drag_x0 = mx; t->drag_y0 = my; }
                else t->psel_anchor = -1;
                return;
            }
            if (t->attach_y > 0 && my == t->attach_y) { if (t->attach_clr_x0 > 0 && mx >= t->attach_clr_x0 && mx <= t->attach_clr_x1) tui_exec_slash_command(t, "/image clear"); return; }
        }
        tui_handle_modal_click(t, mx, my); return;
    }
    if (t->drop_y0 > 0 && my >= t->drop_y0 && my <= t->drop_y1) {
        if (my >= t->drop_y0 + 1 && my <= t->drop_y1 - 1) {
            size_t off = (size_t)(my - (t->drop_y0 + 1));
            if (off < t->drop_vis_count) { t->drop_idx = t->drop_vis_start + off; activate_selected_dropdown(t); }
        }
        return;
    }
    if (t->queue_y0 > 0 && my >= t->queue_y0 && my <= t->queue_y1) {
        size_t qi = (size_t)(my - t->queue_y0);
        if (qi < t->n_queue_vis && t->queue_vis_idx[qi] < t->n_queue) {
            size_t ti = t->queue_vis_idx[qi];
            bool s_hit = t->queue_send_x0[qi] > 0 && mx >= t->queue_send_x0[qi] && mx <= t->queue_send_x1[qi];
            bool e_hit = t->queue_edit_x0[qi] > 0 && mx >= t->queue_edit_x0[qi] && mx <= t->queue_edit_x1[qi];
            bool c_hit = t->queue_cancel_x0[qi] > 0 && mx >= t->queue_cancel_x0[qi] && mx <= t->queue_cancel_x1[qi];
            if (s_hit || e_hit || c_hit) {
                t->queue_y0 = t->queue_y1 = 0; t->n_queue_vis = 0;
                if (s_hit) tui_send_queued_now(t, ti); else if (e_hit) tui_begin_edit_queued(t, ti); else tui_cancel_queued(t, ti);
            }
        }
        return;
    }
    if (t->attach_y > 0 && my == t->attach_y) {
        if (t->attach_clr_x0 > 0 && mx >= t->attach_clr_x0 && mx <= t->attach_clr_x1) tui_exec_slash_command(t, "/image clear");
        return;
    }
    if (t->prompt_y0 > 0 && my >= t->prompt_y0 && my <= t->prompt_y1) {
        t->focus = 0; t->desired_col = -1;
        if (my >= t->prompt_y0 + 1 && my <= t->prompt_y1 - 1) {
            t->cursor = prompt_pos_at_xy(t, mx, my);
            t->psel_anchor = (ssize_t)t->cursor; t->drag_kind = 1; t->drag_moved = false; t->csel_active = false; t->drag_x0 = mx; t->drag_y0 = my;
        } else t->psel_anchor = -1;
        return;
    }
    if (my == t->rows) { tui_handle_footer_click(t, mx); return; }
    if (t->welcome_x0 > 0 && mx >= t->welcome_x0 && mx <= t->welcome_x1) {
        static const char *const wcmds[4] = { "/new", "/resume", "/changelog", "/quit" };
        for (int wi = 0; wi < 4; wi++) if (my == t->welcome_y_sc[wi]) { tui_exec_slash_command(t, wcmds[wi]); return; }
    }
    if (t->chat_y0 > 0 && my >= t->chat_y0 && my <= t->chat_y1 && chat_has_entries(t)) {
        int li = (int)t->chat_vis_start + (my - t->chat_y0), col = mx > 1 ? mx - 1 : 0;
        for (size_t i = 0; i < t->n_spans; i++) {
            if (li >= t->spans[i].start_line && li < t->spans[i].end_line && t->spans[i].entry_idx >= 0 && (size_t)t->spans[i].entry_idx < t->n_entries) {
                Entry *se = &t->entries[t->spans[i].entry_idx];
                if (se->kind == ENT_SUBAGENT && se->subagent_idx >= 0 && li == t->spans[i].start_line) { t->sel_entry = t->spans[i].entry_idx; t->focus = 1; tui_subagent_open_modal(t, se->subagent_idx); return; }
                break;
            }
        }
        t->psel_anchor = -1; t->csel_active = false; t->drag_kind = 2; t->drag_moved = false; t->drag_x0 = mx; t->drag_y0 = my;
        t->csel_l0 = t->csel_l1 = li; t->csel_c0 = t->csel_c1 = col;
    } else if (my > t->chat_y1) t->focus = 0;
}

static void handle_mouse_drag(TuiState *t, int mx, int my) {
    bool dash_p = (t->modal.type == MODAL_PICKER && t->modal.dashboard && !t->modal.filter_focus);
    if ((t->modal.type != MODAL_NONE && !(dash_p && t->drag_kind == 1)) || t->drag_kind == 0) { t->drag_kind = 0; return; }
    if (t->drag_kind == 1) {
        if (t->prompt_y0 <= 0 || t->prompt_y1 < t->prompt_y0 + 2) { t->drag_kind = 0; return; }
        if (my < t->prompt_y0 + 1 && t->prompt_scroll > 0) t->prompt_scroll--;
        else if (my > t->prompt_y1 - 1) t->prompt_scroll++;
        size_t pos = prompt_pos_at_xy(t, mx, my);
        if (pos != t->cursor || mx != t->drag_x0 || my != t->drag_y0) t->drag_moved = true;
        t->cursor = pos;
    } else if (t->drag_kind == 2 && t->chat_y0 > 0 && t->chat_y1 >= t->chat_y0) {
        int ry = my, li;
        if (ry < t->chat_y0) { t->scroll_from_bottom++; ry = t->chat_y0; li = t->chat_vis_start > 0 ? (int)t->chat_vis_start - 1 : 0; }
        else if (ry > t->chat_y1) {
            if (t->scroll_from_bottom > 0) t->scroll_from_bottom--;
            ry = t->chat_y1; li = (int)t->chat_vis_start + (ry - t->chat_y0) + 1;
        } else li = (int)t->chat_vis_start + (ry - t->chat_y0);
        if (li < 0) li = 0;
        if (t->total_chat_lines > 0 && li >= (int)t->total_chat_lines) li = (int)t->total_chat_lines - 1;
        int col = mx > 1 ? mx - 1 : 0;
        if (li != t->csel_l0 || abs(col - t->csel_c0) >= 2) { t->drag_moved = true; t->csel_active = true; }
        t->csel_l1 = li; t->csel_c1 = col;
    }
}

static void handle_mouse_up(TuiState *t, int mx, int my) {
    if ((t->drag_kind == 1 || t->drag_kind == 2) && (mx != t->drag_x0 || my != t->drag_y0)) handle_mouse_drag(t, mx, my);
    int dk = t->drag_kind; t->drag_kind = 0;
    if (dk == 1) {
        if (t->drag_moved && psel_copy(t)) return;
        if (t->psel_anchor == (ssize_t)t->cursor) t->psel_anchor = -1;
    } else if (dk == 2) {
        if (t->drag_moved && t->csel_active) tui_copy_chat_selection(t);
        else { t->csel_active = false; chat_single_click(t, t->drag_x0, t->drag_y0); }
    }
}

void tui_handle_key(TuiState *t, const KeyEv *k) {
    if (k->code == K_M_CLICK) { handle_mouse_click(t, k->mx, k->my); return; }
    if (k->code == K_M_DRAG) { handle_mouse_drag(t, k->mx, k->my); return; }
    if (k->code == K_M_UP) { handle_mouse_up(t, k->mx, k->my); return; }
    if ((k->code == K_F3 || k->code == K_CTRL_BSLASH) && t->modal.type != MODAL_APPROVAL) { tui_toggle_dashboard(t); return; }
    bool dash_p = (t->modal.type == MODAL_PICKER && t->modal.dashboard && !t->modal.filter_focus);
    if (t->modal.type != MODAL_NONE && !dash_p) { t->drag_kind = 0; tui_handle_modal_key(t, k); return; }
    if (dash_p) {
        t->focus = 0;
        if (k->code == K_ESC || k->code == K_CTRL_F || k->code == K_PGUP || k->code == K_PGDN || k->code == K_MW_UP || k->code == K_MW_DN) { tui_handle_modal_key(t, k); return; }
        if (k->code == K_TAB) { t->modal.filter_focus = true; return; }
        if (k->code == K_ENTER) {
            t->psel_anchor = -1;
            if (t->cursor > 0 && t->prompt.data && t->prompt.data[t->cursor - 1] == '\\') { tui_prompt_del(&t->prompt, t->cursor - 1, t->cursor, &t->cursor); tui_prompt_ins(&t->prompt, &t->cursor, "\n", 1); return; }
            tui_handle_modal_key(t, k); return;
        }
        if (k->code == K_UP || k->code == K_DOWN) { t->psel_anchor = -1; if (!move_prompt_vert(t, k->code == K_UP)) tui_handle_modal_key(t, k); return; }
    }
    if (k->code != K_UP && k->code != K_DOWN && k->code != K_SUP && k->code != K_SDOWN) t->desired_col = -1;
    switch (k->code) {
    case K_CTRL_Q: t->running = false; return;
    case K_CTRL_SHIFT_C:
        if (psel_copy(t)) return;
        if (t->csel_active) { tui_copy_chat_selection(t); return; }
        return;
    case K_CTRL_D:
        if (t->focus == 1) t->scroll_from_bottom = t->scroll_from_bottom > 10 ? t->scroll_from_bottom - 10 : 0;
        else if (t->prompt.len > 0) { if (!psel_delete(t) && t->cursor < t->prompt.len) tui_prompt_del(&t->prompt, t->cursor, tui_utf8_next(t->prompt.data, t->prompt.len, t->cursor), &t->cursor); tui_rebuild_dropdown(t); }
        else t->running = false;
        return;
    case K_CTRL_C: {
        if (psel_copy(t)) { t->psel_anchor = -1; return; }
        if (t->csel_active) { tui_copy_chat_selection(t); t->csel_active = false; return; }
        uint64_t now = now_ms();
        if (t->prompt.len) { buf_clear(&t->prompt); t->cursor = 0; t->prompt_scroll = 0; t->psel_anchor = -1; tui_rebuild_dropdown(t); tui_set_toast(t, "cleared"); }
        else if (t->busy) { tui_cancel_turn(t); tui_set_toast(t, "stopping turn..."); }
        else if (now - t->last_ctrlc_ms <= CTRLC_QUIT_MS) t->running = false;
        else { t->last_ctrlc_ms = now; tui_set_toast(t, "press Ctrl+C again to quit"); }
        return;
    }
    case K_CTRL_X: if (t->busy) { tui_cancel_turn(t); tui_set_toast(t, "stopping turn..."); } else tui_open_keyhelp(t, false); return;
    case K_CTRL_B: if (t->busy && t->bg_ptr) { __atomic_store_n(t->bg_ptr, 1, __ATOMIC_RELEASE); tui_set_toast(t, "moving running work to background..."); return; } break;
    case K_CTRL_E: tui_toggle_thinking(t); return;
    case K_CTRL_G:
        if (t->focus == 1 && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries && t->entries[t->sel_entry].kind == ENT_SUBAGENT && t->entries[t->sel_entry].subagent_idx >= 0)
            tui_subagent_open_modal(t, t->entries[t->sel_entry].subagent_idx);
        else if (t->n_subagents > 0) tui_subagent_open_latest(t);
        else tui_set_toast(t, "no subagents in this session");
        return;
    case K_CTRL_V: tui_attach_clipboard_or_text(t); return;
    case K_SUPER_V: { uint64_t now = now_ms(); if (now - t->last_clip_ms >= 500) { t->last_clip_ms = now; tui_attach_clipboard_or_text(t); } return; }
    case K_F1: case K_CTRL_DOT: tui_open_keyhelp(t, false); return;
    case K_F2: tui_exec_slash_command(t, "/settings"); return;
    case K_CTRL_O: t->expand_all = !t->expand_all; tui_set_toast(t, t->expand_all ? "expanded blocks" : "collapsed blocks"); return;
    case K_CTRL_T: tui_exec_slash_command(t, "/view-plan"); return;
    case K_CTRL_N: if (t->modal.type == MODAL_PICKER && t->modal.dashboard) tui_modal_clear(&t->modal); tui_exec_slash_command(t, "/new"); return;
    case K_CTRL_R: tui_exec_slash_command(t, "/resume"); return;
    case K_CTRL_P: buf_clear(&t->prompt); t->cursor = 0; t->psel_anchor = -1; tui_prompt_ins(&t->prompt, &t->cursor, "/", 1); t->focus = 0; tui_rebuild_dropdown(t); return;
    case K_STAB: tui_cycle_mode(t); return;
    case K_MW_UP: if (t->drop_y0 > 0 && k->my >= t->drop_y0 && k->my <= t->drop_y1) { if (t->drop_idx > 0) t->drop_idx--; } else t->scroll_from_bottom += 3; return;
    case K_MW_DN: if (t->drop_y0 > 0 && k->my >= t->drop_y0 && k->my <= t->drop_y1) { if (t->drop_idx + 1 < t->n_drop) t->drop_idx++; } else t->scroll_from_bottom = t->scroll_from_bottom > 3 ? t->scroll_from_bottom - 3 : 0; return;
    case K_PGUP: case K_PGDN: { size_t p = (t->chat_y0 > 0 && t->chat_y1 >= t->chat_y0) ? (size_t)(t->chat_y1 - t->chat_y0 + 1) : 1; t->scroll_from_bottom = k->code == K_PGUP ? t->scroll_from_bottom + p : (t->scroll_from_bottom > p ? t->scroll_from_bottom - p : 0); return; }
    case K_TAB:
        if (t->focus == 0 && t->n_drop > 0) {
            const DropRow *sel = &t->drop[t->drop_idx]; char filled[512];
            if (t->drop_kind == DROP_ARG) snprintf(filled, sizeof(filled), "%s %s%s", t->drop_cmd, t->drop_flags, sel->value);
            else snprintf(filled, sizeof(filled), "%s ", sel->left);
            buf_clear(&t->prompt); t->cursor = 0; t->psel_anchor = -1; tui_prompt_ins(&t->prompt, &t->cursor, filled, strlen(filled)); tui_rebuild_dropdown(t); return;
        }
        t->focus = !t->focus;
        if (t->focus == 1 && t->n_entries) { if (t->sel_entry < 0 || (size_t)t->sel_entry >= t->n_entries) t->sel_entry = (int)t->n_entries - 1; t->sel_scroll_dirty = true; }
        return;
    }
    if (t->focus == 1) {
        if (k->code == K_UP || (k->code == K_CHAR && k->ch[0] == 'k')) { if (t->sel_entry > 0) { t->sel_entry--; t->sel_scroll_dirty = true; } else t->scroll_from_bottom++; }
        else if (k->code == K_DOWN || (k->code == K_CHAR && k->ch[0] == 'j')) { if (t->sel_entry + 1 < (int)t->n_entries) { t->sel_entry++; t->sel_scroll_dirty = true; } else if (t->scroll_from_bottom > 0) t->scroll_from_bottom--; }
        else if ((k->code == K_ENTER || (k->code == K_CHAR && (k->ch[0] == 'o' || k->ch[0] == ' '))) && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries) {
            Entry *se = &t->entries[t->sel_entry];
            if (se->kind == ENT_SUBAGENT && se->subagent_idx >= 0) tui_subagent_open_modal(t, se->subagent_idx);
            else if (k->code == K_ENTER || (k->code == K_CHAR && k->ch[0] == 'o')) se->expanded = !se->expanded;
        }
        else if ((k->code == K_LEFT || (k->code == K_CHAR && k->ch[0] == 'h')) && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries) t->entries[t->sel_entry].expanded = false;
        else if ((k->code == K_RIGHT || (k->code == K_CHAR && k->ch[0] == 'l')) && t->sel_entry >= 0 && (size_t)t->sel_entry < t->n_entries) t->entries[t->sel_entry].expanded = true;
        else if (k->code == K_ESC) { if (t->csel_active) t->csel_active = false; else t->focus = 0; }
        return;
    }
    if (k->code == K_SLEFT || k->code == K_SRIGHT || k->code == K_SUP || k->code == K_SDOWN || k->code == K_SHOME || k->code == K_SEND) {
        if (t->psel_anchor < 0) t->psel_anchor = (ssize_t)t->cursor;
        if (k->code == K_SLEFT && t->cursor > 0) t->cursor = tui_utf8_prev(t->prompt.data, t->cursor);
        else if (k->code == K_SRIGHT && t->cursor < t->prompt.len) t->cursor = tui_utf8_next(t->prompt.data, t->prompt.len, t->cursor);
        else if (k->code == K_SUP || k->code == K_SDOWN) { if (!move_prompt_vert(t, k->code == K_SUP)) t->cursor = k->code == K_SUP ? 0 : t->prompt.len; }
        else if (k->code == K_SHOME) { while (t->cursor > 0 && t->prompt.data[t->cursor - 1] != '\n') t->cursor--; }
        else if (k->code == K_SEND) { while (t->cursor < t->prompt.len && t->prompt.data[t->cursor] != '\n') t->cursor++; }
        if (t->cursor == (size_t)t->psel_anchor) t->psel_anchor = -1;
        else psel_copy(t);
        return;
    }
    size_t slo = 0, shi = 0; bool has_psel = tui_psel_bounds(t, &slo, &shi);
    if (k->code == K_ESC) {
        if (t->csel_active) { t->csel_active = false; return; }
        if (has_psel) { t->psel_anchor = -1; return; }
        uint64_t now = now_ms();
        if (t->editing_queue_idx >= 0 && (!t->prompt.len || now - t->last_esc_ms <= ESC_ESC_MS)) {
            t->editing_queue_idx = -1;
            if (t->prompt.len) stash_prompt(t);
            tui_set_toast(t, "cancelled queue edit");
        } else if (t->prompt.len && now - t->last_esc_ms <= ESC_ESC_MS) {
            stash_prompt(t); tui_set_toast(t, "stashed draft (Ctrl+S restores)");
        }
        t->last_esc_ms = now;
    } else if (k->code == K_CTRL_S) {
        t->psel_anchor = -1;
        if (t->prompt.len) { stash_prompt(t); tui_set_toast(t, "stashed draft"); }
        else if (t->stash.len) { tui_prompt_ins(&t->prompt, &t->cursor, t->stash.data, t->stash.len); buf_clear(&t->stash); tui_set_toast(t, "restored draft"); tui_rebuild_dropdown(t); }
    } else if (k->code == K_ENTER) {
        t->psel_anchor = -1;
        if (t->cursor > 0 && t->prompt.data[t->cursor - 1] == '\\') { tui_prompt_del(&t->prompt, t->cursor - 1, t->cursor, &t->cursor); tui_prompt_ins(&t->prompt, &t->cursor, "\n", 1); }
        else if (t->n_drop > 0 && (t->drop_kind == DROP_ARG || (t->drop_kind == DROP_CMD && t->prompt.len && !strchr(t->prompt.data, ' ')))) activate_selected_dropdown(t);
        else tui_submit_prompt(t);
    } else if (k->code == K_NEWLINE) { psel_delete(t); tui_prompt_ins(&t->prompt, &t->cursor, "\n", 1); tui_rebuild_dropdown(t); }
    else if (k->code == K_CHAR) { psel_delete(t); tui_prompt_ins(&t->prompt, &t->cursor, k->ch, k->ch_len); tui_rebuild_dropdown(t); }
    else if (k->code == K_BS) { if (psel_delete(t)) tui_rebuild_dropdown(t); else if (t->cursor > 0) { tui_prompt_del(&t->prompt, tui_utf8_prev(t->prompt.data, t->cursor), t->cursor, &t->cursor); tui_rebuild_dropdown(t); } }
    else if (k->code == K_DEL) { if (psel_delete(t)) tui_rebuild_dropdown(t); else if (t->cursor < t->prompt.len) { tui_prompt_del(&t->prompt, t->cursor, tui_utf8_next(t->prompt.data, t->prompt.len, t->cursor), &t->cursor); tui_rebuild_dropdown(t); } }
    else if (k->code == K_LEFT || k->code == K_CTRL_B) { t->psel_anchor = -1; if (has_psel) t->cursor = slo; else if (t->cursor > 0) t->cursor = tui_utf8_prev(t->prompt.data, t->cursor); }
    else if (k->code == K_RIGHT || k->code == K_CTRL_F) { t->psel_anchor = -1; if (has_psel) t->cursor = shi; else if (t->cursor < t->prompt.len) t->cursor = tui_utf8_next(t->prompt.data, t->prompt.len, t->cursor); }
    else if (k->code == K_WORD_LEFT) { t->psel_anchor = -1; if (t->cursor > 0) t->cursor = tui_word_left_pos(t->prompt.data, t->cursor); }
    else if (k->code == K_WORD_RIGHT) { t->psel_anchor = -1; if (t->cursor < t->prompt.len) t->cursor = word_right_pos(t->prompt.data, t->prompt.len, t->cursor); }
    else if (k->code == K_WORD_BS || k->code == K_CTRL_W) { if (psel_delete(t)) tui_rebuild_dropdown(t); else if (t->cursor > 0) { size_t c = tui_word_left_pos(t->prompt.data, t->cursor); tui_prompt_del(&t->prompt, c, t->cursor, &t->cursor); tui_rebuild_dropdown(t); } }
    else if (k->code == K_WORD_DEL) { if (psel_delete(t)) tui_rebuild_dropdown(t); else if (t->cursor < t->prompt.len) { size_t c = word_right_pos(t->prompt.data, t->prompt.len, t->cursor); tui_prompt_del(&t->prompt, t->cursor, c, &t->cursor); tui_rebuild_dropdown(t); } }
    else if (k->code == K_HOME || k->code == K_CTRL_A) { t->psel_anchor = -1; while (t->cursor > 0 && t->prompt.data[t->cursor - 1] != '\n') t->cursor--; }
    else if (k->code == K_END) { t->psel_anchor = -1; while (t->cursor < t->prompt.len && t->prompt.data[t->cursor] != '\n') t->cursor++; }
    else if (k->code == K_DOC_START) { t->psel_anchor = -1; t->cursor = 0; }
    else if (k->code == K_DOC_END) { t->psel_anchor = -1; t->cursor = t->prompt.len; }
    else if (k->code == K_CTRL_U) { t->psel_anchor = -1; size_t s = t->cursor; while (s > 0 && t->prompt.data[s - 1] != '\n') s--; if (s == t->cursor && s > 0) s--; tui_prompt_del(&t->prompt, s, t->cursor, &t->cursor); tui_rebuild_dropdown(t); }
    else if (k->code == K_CTRL_K) { t->psel_anchor = -1; size_t e = t->cursor; while (e < t->prompt.len && t->prompt.data[e] != '\n') e++; tui_prompt_del(&t->prompt, t->cursor, e, &t->cursor); tui_rebuild_dropdown(t); }
    else if (k->code == K_UP || k->code == K_DOWN) {
        t->psel_anchor = -1; bool up = (k->code == K_UP);
        if (t->n_drop) { if (up && t->drop_idx > 0) t->drop_idx--; else if (!up && t->drop_idx + 1 < t->n_drop) t->drop_idx++; return; }
        if (move_prompt_vert(t, up)) return;
        const char *pin = t->prompt.data ? t->prompt.data : "";
        if (up && t->n_history) {
            if (t->hist_idx < 0) { buf_clear(&t->hist_draft); buf_puts(&t->hist_draft, pin); t->hist_idx = (ssize_t)t->n_history - 1; }
            else if (t->hist_idx > 0) t->hist_idx--;
            buf_clear(&t->prompt); buf_puts(&t->prompt, t->history[t->hist_idx]); t->cursor = t->prompt.len; t->desired_col = -1; tui_rebuild_dropdown(t);
        } else if (!up && t->hist_idx >= 0) {
            if ((size_t)t->hist_idx + 1 < t->n_history) { t->hist_idx++; buf_clear(&t->prompt); buf_puts(&t->prompt, t->history[t->hist_idx]); }
            else { t->hist_idx = -1; buf_clear(&t->prompt); buf_puts(&t->prompt, t->hist_draft.data ? t->hist_draft.data : ""); }
            t->cursor = t->prompt.len; t->desired_col = -1; tui_rebuild_dropdown(t);
        } else t->cursor = up ? 0 : t->prompt.len;
    }
}

bool tui_parse_next_key(const unsigned char *buf, size_t *pos, size_t len, KeyEv *ev) {
    static const struct { const char *seq; int code; } CSIS[] = {
        {"\x1b[A",K_UP},{"\x1b[B",K_DOWN},{"\x1b[C",K_RIGHT},{"\x1b[D",K_LEFT},{"\x1b[H",K_HOME},{"\x1b[1~",K_HOME},{"\x1b[7~",K_HOME},
        {"\x1b[F",K_END},{"\x1b[4~",K_END},{"\x1b[8~",K_END},{"\x1b[5~",K_PGUP},{"\x1b[6~",K_PGDN},{"\x1b[3~",K_DEL},{"\x1b[Z",K_STAB},
        {"\x1b[11~",K_F1},{"\x1b[12~",K_F2},{"\x1b[13~",K_F3},{"\x1b[13;2u",K_NEWLINE},{"\x1b[27;2;13~",K_NEWLINE},
        {"\x1b[46;5u",K_CTRL_DOT},{"\x1b[27;5;46~",K_CTRL_DOT},{"\x1b[118;5u",K_CTRL_V},{"\x1b[27;5;118~",K_CTRL_V},
        {"\x1b[99;6u",K_CTRL_SHIFT_C},{"\x1b[67;6u",K_CTRL_SHIFT_C},{"\x1b[27;6;99~",K_CTRL_SHIFT_C},{"\x1b[27;6;67~",K_CTRL_SHIFT_C},
        {"\x1b[27;9;118~",K_SUPER_V},{"\x1b[118;9u",K_SUPER_V},{"\x1b[27;13;118~",K_SUPER_V},
        {"\x1b[1;3D",K_WORD_LEFT},{"\x1b[1;5D",K_WORD_LEFT},{"\x1b[1;9D",K_WORD_LEFT},{"\x1b[5D",K_WORD_LEFT},{"\x1b[3D",K_WORD_LEFT},
        {"\x1b[1;3C",K_WORD_RIGHT},{"\x1b[1;5C",K_WORD_RIGHT},{"\x1b[1;9C",K_WORD_RIGHT},{"\x1b[5C",K_WORD_RIGHT},{"\x1b[3C",K_WORD_RIGHT},
        {"\x1b[3;3~",K_WORD_DEL},{"\x1b[3;5~",K_WORD_DEL},{"\x1b[1;5H",K_DOC_START},{"\x1b[1;3A",K_DOC_START},{"\x1b[1;9A",K_DOC_START},
        {"\x1b[1;5F",K_DOC_END},{"\x1b[1;3B",K_DOC_END},{"\x1b[1;9B",K_DOC_END},
        {"\x1b[1;2D",K_SLEFT},{"\x1b[1;2C",K_SRIGHT},{"\x1b[1;2A",K_SUP},{"\x1b[1;2B",K_SDOWN},{"\x1b[1;2H",K_SHOME},{"\x1b[1;2F",K_SEND},
    };
    static const int CM[32] = {
        [1]=K_CTRL_A,[2]=K_CTRL_B,[3]=K_CTRL_C,[4]=K_CTRL_D,[5]=K_CTRL_E,[6]=K_CTRL_F,[7]=K_CTRL_G,[8]=K_BS,[9]=K_TAB,[10]=K_NEWLINE,
        [11]=K_CTRL_K,[13]=K_ENTER,[14]=K_CTRL_N,[15]=K_CTRL_O,[16]=K_CTRL_P,[17]=K_CTRL_Q,[18]=K_CTRL_R,[19]=K_CTRL_S,[20]=K_CTRL_T,
        [21]=K_CTRL_U,[22]=K_CTRL_V,[23]=K_CTRL_W,[24]=K_CTRL_X,[28]=K_CTRL_BSLASH
    };
    while (*pos < len) {
        memset(ev, 0, sizeof(*ev));
        unsigned char c = buf[*pos];
        if (c == 0x1b) {
            if (*pos + 1 < len && buf[*pos + 1] == '[') {
                if (*pos + 6 <= len && !memcmp(buf + *pos, "\x1b[200~", 6)) { *pos += 6; ev->code = K_PASTE_START; return true; }
                if (*pos + 6 <= len && !memcmp(buf + *pos, "\x1b[201~", 6)) { *pos += 6; continue; }
                if (*pos + 3 < len && buf[*pos + 2] == '<') {
                    size_t j = *pos + 3; while (j < len && buf[j] != 'M' && buf[j] != 'm') j++;
                    if (j >= len) return false;
                    int mb = 0, mx = 1, my = 1; if (sscanf((const char *)buf + *pos + 3, "%d;%d;%d", &mb, &mx, &my) != 3) { *pos = j + 1; continue; }
                    *pos = j + 1; ev->mx = mx; ev->my = my;
                    if (mb == 64) ev->code = K_MW_UP; else if (mb == 65) ev->code = K_MW_DN;
                    else if ((mb & 32) && (mb & 3) == 0 && buf[j] == 'M') ev->code = K_M_DRAG;
                    else if (!(mb & 32) && (mb & 3) == 0 && buf[j] == 'M') ev->code = K_M_CLICK;
                    else if (buf[j] == 'm' && ((mb & 3) == 0 || (mb & 3) == 3)) ev->code = K_M_UP;
                    else continue;
                    return true;
                }
                size_t j = *pos + 2; while (j < len && !(buf[j] >= '@' && buf[j] <= '~')) j++;
                if (j >= len) return false;
                size_t sl = j - *pos + 1; const char *sq = (const char *)buf + *pos; *pos = j + 1;
                int matched = 0;
                for (size_t i = 0; i < sizeof(CSIS)/sizeof(CSIS[0]); i++) if (strlen(CSIS[i].seq) == sl && !memcmp(sq, CSIS[i].seq, sl)) { matched = CSIS[i].code; break; }
                if (!matched) continue;
                ev->code = matched; return true;
            }
            if (*pos + 1 < len && buf[*pos + 1] == 'O') {
                if (*pos + 2 >= len) return false;
                char f = (char)buf[*pos + 2]; *pos += 3;
                int oc = f=='A'?K_UP:f=='B'?K_DOWN:f=='C'?K_RIGHT:f=='D'?K_LEFT:f=='H'?K_HOME:f=='F'?K_END:f=='P'?K_F1:f=='Q'?K_F2:f=='R'?K_F3:0;
                if (!oc) continue;
                ev->code = oc; return true;
            }
            if (*pos + 1 < len) {
                unsigned char nx = buf[*pos + 1];
                int ec = (nx=='\r'||nx=='\n')?K_NEWLINE:(nx==0x7f||nx==0x08)?K_WORD_BS:(nx=='b'||nx=='B')?K_WORD_LEFT:
                         (nx=='f'||nx=='F')?K_WORD_RIGHT:(nx=='d'||nx=='D')?K_WORD_DEL:(nx=='<')?K_DOC_START:(nx=='>')?K_DOC_END:0;
                if (ec) { *pos += 2; ev->code = ec; return true; }
            }
            *pos += 1; ev->code = K_ESC; return true;
        }
        *pos += 1;
        if (c == 0x7f) { ev->code = K_BS; return true; }
        if (c < 0x20) { if (CM[c]) { ev->code = CM[c]; return true; } continue; }
        size_t st = *pos - 1, en = tui_utf8_next((const char *)buf, len, st);
        ev->ch_len = (en - st > 7) ? 7 : (en - st); memcpy(ev->ch, buf + st, ev->ch_len);
        *pos = en; ev->code = K_CHAR; return true;
    }
    return false;
}
