#include "tui_internal.h"

void tui_handle_modal_key(TuiState *t, const KeyEv *k);

void tui_resolve_app_hotkey(TuiState *t, char hc, uint64_t now) {
    Modal *m = &t->modal;
    if (m->app_confirm_always) {
        m->app_confirm_always = false;
        if (hc == 'y') tui_apply_approval(t, APPROVE_ALWAYS);
    } else if (hc == 'y') {
        tui_apply_approval(t, APPROVE_ONCE);
    } else if (hc == 'n') {
        tui_apply_approval(t, APPROVE_DENY);
    } else if (hc == 'a' && m->app_remember) {
        m->app_confirm_always = true;
        m->app_yes_sel = false;
        m->app_from_key = true;
        m->app_armed_ms = now + DIALOG_ARM_MS;
    }
}

static void app_type_char(TuiState *t, char ch) {
    t->modal.app_typed = true;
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
            ApprovalDecision d = m->app_remember
                ? (m->app_sel == 0 ? APPROVE_ONCE : m->app_sel == 1 ? APPROVE_ALWAYS : APPROVE_DENY)
                : (m->app_sel == 0 ? APPROVE_ONCE : APPROVE_DENY);
            if (d == APPROVE_ALWAYS) {
                m->app_confirm_always = true; m->app_yes_sel = false; m->app_from_key = false;
                m->app_armed_ms = now + DIALOG_ARM_MS;
            } else tui_apply_approval(t, d);
        } else if (t->prompt.len) {
            tui_queue_push(t, t->prompt.data);
            buf_clear(&t->prompt); t->cursor = 0;
            tui_set_toast(t, "queued prompt");
        }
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
            } else {
                bool fk = m->app_from_key; m->app_confirm_always = false;
                if (fk) app_type_char(t, 'a');
                app_type_char(t, ch);
            }
        } else if (!m->app_typed && !t->prompt.len && now >= m->app_armed_ms &&
                   (ch == 'y' || ch == 'n' || (ch == 'a' && m->app_remember))) {
            if (!win) tui_resolve_app_hotkey(t, ch, now);
            else {
                m->app_hot_ch = ch; m->app_hot_exp_ms = now + win;
                snprintf(m->app_note, sizeof(m->app_note), ch == 'y' ? "y: allow once..." : ch == 'a' ? "a: allow always?..." : "n: deny...");
            }
        } else app_type_char(t, ch);
    } else if (k->code == K_BS && t->cursor > 0) {
        tui_prompt_del(&t->prompt, tui_utf8_prev(t->prompt.data, t->cursor), t->cursor, &t->cursor);
    }
}

static void exec_picker_selection(TuiState *t, ModalAct act, const char *act_arg, char *val) {
    if (!*val) return;
    if (act == ACT_MODE || act == ACT_CYCLE_ALWAYS) {
        bool so = !strcmp(act_arg, "session");
        if (!strcmp(val, "cancel")) { if (act == ACT_CYCLE_ALWAYS) tui_set_cfg(t, "permission_mode", "ask", !so, false, NULL); }
        else tui_set_cfg(t, "permission_mode", val, !so, false, NULL);
    } else if (act == ACT_MODEL) {
        if (!strcmp(val, "__custom_model")) {
            tui_open_input_modal(t, ACT_MODEL_CUSTOM, "Custom model id", NULL,
                                 "provider:model or model id \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, act_arg);
        } else {
            bool so = !strcmp(act_arg, "session");
            tui_set_cfg(t, "default_model", val, !so, false, NULL);
        }
    } else if (act == ACT_PROVIDER) {
        tui_set_cfg(t, "provider", val, true, false, NULL);
    } else if (act == ACT_RESUME) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else tui_resume_session_id(t, val);
    } else if (act == ACT_DASH) {
        if (!strcmp(val, "__dash_cur")) {}
        else if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else if (!strcmp(val, "__dash_new")) tui_exec_slash_command(t, "/new");
        else if (!strcmp(val, "__dash_resume")) tui_exec_slash_command(t, "/resume");
        else tui_resume_session_id(t, val);
    } else if (act == ACT_DELETE && !strcmp(val, "yes")) {
        if (t->busy) tui_add_notice(t, "agent is busy \xe2\x80\x94 cancel turn first", 1);
        else { session_delete(t->s->session_id, t->s->tctx.cwd); tui_reset_fresh_session(t, "deleted session"); }
    } else if (act == ACT_LOGOUT && !strcmp(val, "yes")) {
        remove_api_key(t->s->provider, false);
        tui_add_notice(t, "removed API key", 0);
    } else if (act == ACT_SETTINGS) {
        if (!strcmp(val, "__settings_json")) {
            Buf sb; buf_init(&sb); setting_show_all(&t->s->cfg, &sb);
            tui_open_text_modal(t, "Settings (JSON)", sb.data ? sb.data : "{}");
            buf_free(&sb);
        } else if (!strcmp(val, "__max_agents_input")) {
            tui_open_input_modal(t, ACT_MAX_AGENTS, "Max agents",
                                 "0 or off = default, 1 = solo (no subagents), >1 = max concurrent.",
                                 "number or off \xc2\xb7 Enter saves \xc2\xb7 Esc cancels", false, "");
        } else if (!strncmp(val, "__cmd:", 6)) {
            tui_exec_slash_command(t, val + 6);
        } else {
            char *eq = strchr(val, '=');
            if (eq) {
                *eq = '\0';
                bool so = !strcmp(act_arg, "session"), pr = !strcmp(act_arg, "project");
                tui_set_cfg(t, val, eq + 1, !so && !pr, pr, NULL);
            }
        }
    }
}

size_t tui_picker_filtered_indices(const Modal *m, size_t *out, size_t cap) {
    if (!m || !out || cap == 0) return 0;
    size_t n = 0; bool filtering = m->searchable && m->input.len > 0;
    for (size_t i = 0; i < m->n_items && n < cap; i++) {
        const PickItem *it = &m->items[i];
        if (it->group) continue;
        if (filtering) {
            if (it->value && !strcmp(it->value, "__custom_model")) continue;
            if (!tui_tokens_match(it->label, it->hint, it->value, m->input.data)) continue;
        }
        out[n++] = i;
    }
    return n;
}

static void handle_picker_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    size_t *filt = m->n_items ? (size_t *)malloc(m->n_items * sizeof(size_t)) : NULL;
    size_t nf = filt ? tui_picker_filtered_indices(m, filt, m->n_items) : 0;
    if (m->pick_idx >= nf) m->pick_idx = nf ? nf - 1 : 0;
    if (k->code == K_ESC) {
        if (m->searchable && m->input.len > 0) { buf_clear(&m->input); m->pick_idx = 0; }
        else tui_modal_clear(m);
    } else if (m->searchable && (k->code == K_BS || k->code == K_WORD_BS || k->code == K_CTRL_W)) {
        if (k->code == K_BS) {
            if (m->input.len > 0) { m->input.len = tui_utf8_prev(m->input.data, m->input.len); m->input.data[m->input.len] = '\0'; m->pick_idx = 0; }
        } else if (m->input.len > 0) {
            m->input.len = tui_word_left_pos(m->input.data, m->input.len);
            m->input.data[m->input.len] = '\0'; m->pick_idx = 0;
        }
    } else if (m->searchable && k->code == K_CTRL_U) {
        buf_clear(&m->input); m->pick_idx = 0;
    } else if (m->searchable && k->code == K_CHAR) {
        buf_push(&m->input, k->ch, k->ch_len); m->pick_idx = 0;
    } else if ((k->code == K_UP || k->code == K_MW_UP) && m->pick_idx > 0) m->pick_idx--;
    else if ((k->code == K_DOWN || k->code == K_MW_DN) && m->pick_idx + 1 < nf) m->pick_idx++;
    else if (k->code == K_PGUP) m->pick_idx = m->pick_idx > 8 ? m->pick_idx - 8 : 0;
    else if (k->code == K_PGDN && nf) m->pick_idx = m->pick_idx + 8 < nf ? m->pick_idx + 8 : nf - 1;
    else if (k->code == K_HOME) m->pick_idx = 0;
    else if (k->code == K_END && nf) m->pick_idx = nf - 1;
    else if (k->code == K_ENTER && (nf > 0 || (m->searchable && m->act == ACT_MODEL && m->input.len > 0))) {
        char *val = (nf > 0) ? bs_strdup(m->items[filt[m->pick_idx]].value) : bs_strdup(m->input.data);
        char act_arg[160]; snprintf(act_arg, sizeof(act_arg), "%s", m->act_arg);
        ModalAct act = m->act;
        tui_modal_clear(m);
        exec_picker_selection(t, act, act_arg, val);
        free(val);
    }
    free(filt);
}

static void handle_input_modal_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    if (k->code == K_ESC) tui_modal_clear(m);
    else if (k->code == K_BS && m->input.len > 0) {
        m->input.len = tui_utf8_prev(m->input.data, m->input.len);
        m->input.data[m->input.len] = '\0';
    } else if (k->code == K_CTRL_U) buf_clear(&m->input);
    else if ((k->code == K_CTRL_W || k->code == K_WORD_BS) && m->input.len > 0) {
        m->input.len = tui_word_left_pos(m->input.data, m->input.len);
        m->input.data[m->input.len] = '\0';
    } else if (k->code == K_CHAR) buf_push(&m->input, k->ch, k->ch_len);
    else if (k->code == K_ENTER) {
        char *val = bs_strdup(m->input.data ? m->input.data : "");
        trim_ascii(val);
        ModalAct act = m->act;
        char arg[160]; snprintf(arg, sizeof(arg), "%s", m->act_arg);
        if (!*val) { snprintf(m->err, sizeof(m->err), "value cannot be empty"); free(val); return; }
        if (act == ACT_MAX_AGENTS) {
            const char *nv = (!strcasecmp(val, "off") || !strcasecmp(val, "default") || !strcasecmp(val, "none")) ? "0" : val;
            bool ok_num = (*nv != '\0');
            for (size_t i = 0; nv[i]; i++) if (!isdigit((unsigned char)nv[i])) { ok_num = false; break; }
            if (!ok_num) { snprintf(m->err, sizeof(m->err), "enter a non-negative integer or off"); free(val); return; }
            tui_modal_clear(m);
            tui_set_cfg(t, "max_agents", nv, true, false, NULL);
        } else {
            tui_modal_clear(m);
            if (act == ACT_LOGIN) tui_add_notice(t, save_api_key(arg, val) == 0 ? "API key saved" : "save failed", 0);
            else if (act == ACT_RENAME) tui_add_notice(t, session_rename(arg, val) == 0 ? "session renamed" : "rename failed", 0);
            else if (act == ACT_MODEL_CUSTOM) { bool so = !strcmp(arg, "session"); tui_set_cfg(t, "default_model", val, !so, false, NULL); }
        }
        free(val);
    }
}

void tui_subagent_handle_key(TuiState *t, const KeyEv *k) {
    if (!t || !k) return;
    size_t page = (size_t)(t->rows > 8 ? t->rows - 7 : 4);
    if (k->code == K_ESC || k->code == K_BS || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'q')) {
        tui_modal_clear(&t->modal);
    } else if (k->code == K_LEFT || k->code == K_STAB) {
        tui_subagent_switch(t, -1);
    } else if (k->code == K_RIGHT || k->code == K_TAB) {
        tui_subagent_switch(t, 1);
    } else if (k->code == K_UP || k->code == K_MW_UP || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'k')) {
        size_t step = (k->code == K_MW_UP) ? 3 : 1;
        t->sub_scroll = t->sub_scroll > step ? t->sub_scroll - step : 0;
        t->sub_follow = false;
    } else if (k->code == K_DOWN || k->code == K_MW_DN || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'j')) {
        size_t step = (k->code == K_MW_DN) ? 3 : 1;
        t->sub_scroll = (t->sub_scroll + step < t->sub_max_scroll) ? t->sub_scroll + step : t->sub_max_scroll;
        if (t->sub_scroll >= t->sub_max_scroll) t->sub_follow = true;
    } else if (k->code == K_PGUP || k->code == K_CTRL_U) {
        t->sub_scroll = t->sub_scroll > page ? t->sub_scroll - page : 0;
        t->sub_follow = false;
    } else if (k->code == K_PGDN || k->code == K_CTRL_D) {
        t->sub_scroll = (t->sub_scroll + page < t->sub_max_scroll) ? t->sub_scroll + page : t->sub_max_scroll;
        if (t->sub_scroll >= t->sub_max_scroll) t->sub_follow = true;
    } else if (k->code == K_HOME || k->code == K_DOC_START || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'g')) {
        t->sub_scroll = 0;
        t->sub_follow = false;
    } else if (k->code == K_END || k->code == K_DOC_END || (k->code == K_CHAR && k->ch_len == 1 && k->ch[0] == 'G')) {
        t->sub_scroll = t->sub_max_scroll;
        t->sub_follow = true;
    }
}

void tui_handle_modal_key(TuiState *t, const KeyEv *k) {
    Modal *m = &t->modal;
    uint64_t now = now_ms();
    if (m->type == MODAL_APPROVAL) handle_approval_key(t, k, now);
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

bool tui_parse_next_key(const unsigned char *buf, size_t *pos, size_t len, KeyEv *ev) {
    static const struct { const char *seq; int code; } CSIS[] = {
        {"\x1b[A",K_UP},{"\x1b[B",K_DOWN},{"\x1b[C",K_RIGHT},{"\x1b[D",K_LEFT},
        {"\x1b[H",K_HOME},{"\x1b[1~",K_HOME},{"\x1b[7~",K_HOME},
        {"\x1b[F",K_END},{"\x1b[4~",K_END},{"\x1b[8~",K_END},
        {"\x1b[5~",K_PGUP},{"\x1b[6~",K_PGDN},{"\x1b[3~",K_DEL},{"\x1b[Z",K_STAB},
        {"\x1b[11~",K_F1},{"\x1b[12~",K_F2},{"\x1b[13~",K_F3},
        {"\x1b[13;2u",K_NEWLINE},{"\x1b[27;2;13~",K_NEWLINE},
        {"\x1b[46;5u",K_CTRL_DOT},{"\x1b[27;5;46~",K_CTRL_DOT},
        {"\x1b[118;5u",K_CTRL_V},{"\x1b[27;5;118~",K_CTRL_V},
        {"\x1b[27;9;118~",K_SUPER_V},{"\x1b[118;9u",K_SUPER_V},{"\x1b[27;13;118~",K_SUPER_V},
        {"\x1b[1;3D",K_WORD_LEFT},{"\x1b[1;5D",K_WORD_LEFT},{"\x1b[1;9D",K_WORD_LEFT},{"\x1b[5D",K_WORD_LEFT},{"\x1b[3D",K_WORD_LEFT},
        {"\x1b[1;3C",K_WORD_RIGHT},{"\x1b[1;5C",K_WORD_RIGHT},{"\x1b[1;9C",K_WORD_RIGHT},{"\x1b[5C",K_WORD_RIGHT},{"\x1b[3C",K_WORD_RIGHT},
        {"\x1b[3;3~",K_WORD_DEL},{"\x1b[3;5~",K_WORD_DEL},
        {"\x1b[1;5H",K_DOC_START},{"\x1b[1;3A",K_DOC_START},{"\x1b[1;9A",K_DOC_START},
        {"\x1b[1;5F",K_DOC_END},{"\x1b[1;3B",K_DOC_END},{"\x1b[1;9B",K_DOC_END},
        {"\x1b[1;2D",K_LEFT},{"\x1b[1;2C",K_RIGHT},
    };
    static const int CM[32] = {
        [1]=K_CTRL_A,[2]=K_CTRL_B,[3]=K_CTRL_C,[4]=K_CTRL_D,[5]=K_CTRL_E,[6]=K_CTRL_F,[7]=K_CTRL_G,
        [8]=K_BS,[9]=K_TAB,[10]=K_NEWLINE,[11]=K_CTRL_K,[13]=K_ENTER,[14]=K_CTRL_N,
        [15]=K_CTRL_O,[16]=K_CTRL_P,[17]=K_CTRL_Q,[18]=K_CTRL_R,[19]=K_CTRL_S,[20]=K_CTRL_T,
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
                    size_t j = *pos + 3;
                    while (j < len && buf[j] != 'M' && buf[j] != 'm') j++;
                    if (j >= len) return false;
                    int mb = 0, mx = 1, my = 1;
                    sscanf((const char *)buf + *pos + 3, "%d;%d;%d", &mb, &mx, &my);
                    *pos = j + 1; ev->mx = mx; ev->my = my;
                    if (mb == 64) ev->code = K_MW_UP;
                    else if (mb == 65) ev->code = K_MW_DN;
                    else if (!(mb & 32) && (mb & 3) == 0 && buf[j] == 'M') ev->code = K_M_CLICK;
                    else continue;
                    return true;
                }
                size_t j = *pos + 2;
                while (j < len && !(buf[j] >= '@' && buf[j] <= '~')) j++;
                if (j >= len) return false;
                size_t sl = j - *pos + 1;
                const char *sq = (const char *)buf + *pos;
                *pos = j + 1;
                int matched = 0;
                for (size_t i = 0; i < sizeof(CSIS) / sizeof(CSIS[0]); i++) {
                    if (strlen(CSIS[i].seq) == sl && !memcmp(sq, CSIS[i].seq, sl)) { matched = CSIS[i].code; break; }
                }
                if (!matched) continue;
                ev->code = matched;
                return true;
            }
            if (*pos + 1 < len && buf[*pos + 1] == 'O') {
                if (*pos + 2 >= len) return false;
                char f = (char)buf[*pos + 2]; *pos += 3;
                int oc = f == 'A' ? K_UP : f == 'B' ? K_DOWN : f == 'C' ? K_RIGHT : f == 'D' ? K_LEFT :
                         f == 'H' ? K_HOME : f == 'F' ? K_END : f == 'P' ? K_F1 : f == 'Q' ? K_F2 : f == 'R' ? K_F3 : 0;
                if (!oc) continue;
                ev->code = oc; return true;
            }
            if (*pos + 1 < len) {
                unsigned char nx = buf[*pos + 1];
                if (nx == '\r' || nx == '\n') { *pos += 2; ev->code = K_NEWLINE; return true; }
                if (nx == 0x7f || nx == 0x08) { *pos += 2; ev->code = K_WORD_BS; return true; }
                if (nx == 'b' || nx == 'B') { *pos += 2; ev->code = K_WORD_LEFT; return true; }
                if (nx == 'f' || nx == 'F') { *pos += 2; ev->code = K_WORD_RIGHT; return true; }
                if (nx == 'd' || nx == 'D') { *pos += 2; ev->code = K_WORD_DEL; return true; }
                if (nx == '<') { *pos += 2; ev->code = K_DOC_START; return true; }
                if (nx == '>') { *pos += 2; ev->code = K_DOC_END; return true; }
            }
            *pos += 1; ev->code = K_ESC; return true;
        }
        *pos += 1;
        if (c == 0x7f) { ev->code = K_BS; return true; }
        if (c < 0x20) { if (CM[c]) { ev->code = CM[c]; return true; } continue; }
        size_t st = *pos - 1, en = tui_utf8_next((const char *)buf, len, st);
        ev->ch_len = (en - st > 7) ? 7 : (en - st);
        memcpy(ev->ch, buf + st, ev->ch_len);
        *pos = en; ev->code = K_CHAR; return true;
    }
    return false;
}
