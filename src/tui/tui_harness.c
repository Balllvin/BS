#include "bs_agent.h"
#include <termios.h>

static const char *active_harness_name(const TuiState *t) {
    const char *raw = (t && t->s && t->s->harness[0]) ? t->s->harness : "native";
    const char *cn = t && t->s ? harness_canonical_name(&t->s->cfg, raw) : NULL;
    return cn ? cn : raw;
}

int tui_render_harness_pill(TuiState *t, Buf *b, int *used, int max_x) {
    if (!t || !t->s || !b || !used) return 0;
    const char *hn = t->s->harness_badge[0] ? t->s->harness_badge : (t->s->harness[0] ? t->s->harness : "native");
    char pill[72];
    snprintf(pill, sizeof(pill), " %s ", hn);
    int pw = (int)tui_utf8_cols(pill, strlen(pill));
    if (*used + pw > max_x) {
        t->bar_harness_x0 = 0;
        t->bar_harness_x1 = 0;
        return 0;
    }
    int bg = (int)t->s->harness_color;
    if (bg < 0 || bg >= 23) bg = C_BG_HL;
    int fg = (bg == C_BG_HL) ? C_FG_DARK : C_BG;
    bool bold = (bg != C_BG_HL);
    int start_col = *used + 1;
    tui_b_fg(b, fg);
    tui_b_bg(b, bg);
    if (bold) buf_puts(b, "\x1b[1m");
    tui_b_clip(b, pill, max_x - *used, used);
    tui_b_rst(b);
    tui_b_bg(b, C_BG_MAIN);
    t->bar_harness_x0 = start_col;
    t->bar_harness_x1 = *used;
    return *used - (start_col - 1);
}

static void open_harness_picker_scope(TuiState *t, const char *scope) {
    bool so = scope && !strcmp(scope, "session");
    bool pr = scope && !strcmp(scope, "project");
    const char *title = so ? "Harness (this session)" : pr ? "Harness (project)" : "Harness (pinned)";
    const char *scope_lbl = so ? "Scope: this session only  (switch to pinned)"
                               : pr ? "Scope: project (.bs/config.json)  (switch to session)"
                                    : "Scope: pinned (user)  (switch to session)";
    tui_open_picker(t, ACT_HARNESS, title, "Select execution harness \xc2\xb7 Enter applies \xc2\xb7 Esc cancels", false);
    t->modal.searchable = true;
    snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
    tui_modal_add_item(&t->modal, scope_lbl, "__toggle_scope", "Enter toggles", false);

    const HarnessConfig *list[64];
    size_t n = harness_list_configs(&t->s->cfg, list, 64);
    const char *act = active_harness_name(t);
    size_t sel_idx = 0;
    for (size_t i = 0; i < n; i++) {
        char det[PATH_MAX] = "", lbl[80], hint[PATH_MAX + 160], bpfx[48] = "", rsfx[32] = "", lsfx[80] = "";
        const HarnessConfig *hc = list[i];
        bool ok = harness_probe(hc, det, sizeof(det));
        bool is_act = hc->name && !strcmp(hc->name, act);
        const char *proto = hc->protocol ? hc->protocol : "native";
        const char *rl = bs_harness_resolve_lora_cfg(&t->s->cfg, hc->name, is_act ? t->s->lora_override : NULL);
        if (rl && *rl && strcasecmp(rl, "none") && strcasecmp(rl, "off"))
            snprintf(lsfx, sizeof(lsfx), " \xc2\xb7 lora:%.63s", rl);
        if (hc->ui_badge && hc->ui_badge[0] && (!hc->name || strcmp(hc->ui_badge, hc->name) != 0))
            snprintf(bpfx, sizeof(bpfx), "[%.28s] ", hc->ui_badge);
        if (hc->ui_reasoning && hc->ui_reasoning[0] && strcmp(hc->ui_reasoning, "inherit") != 0)
            snprintf(rsfx, sizeof(rsfx), " \xc2\xb7 %.16s", hc->ui_reasoning);
        snprintf(lbl, sizeof(lbl), "%s %.48s", is_act ? "*" : " ", hc->name ? hc->name : "");
        if (ok) snprintf(hint, sizeof(hint), "%s%.16s \xc2\xb7 ready%s%s", bpfx, proto, rsfx, lsfx);
        else snprintf(hint, sizeof(hint), "%s%.16s \xc2\xb7 missing (%.512s)%s%s", bpfx, proto, det[0] ? det : "not found", rsfx, lsfx);
        if (is_act) sel_idx = t->modal.n_items;
        tui_modal_add_item(&t->modal, lbl, hc->name, hint, false);
    }
    t->modal.pick_idx = sel_idx;
}

void tui_open_harness_picker(TuiState *t, bool session_only) {
    if (!t || !t->s) return;
    open_harness_picker_scope(t, session_only ? "session" : "user");
}

static void apply_harness_choice(TuiState *t, const char *raw, const char *scope, bool as_toast) {
    if (t->busy) { tui_add_notice(t, "stop the current turn before switching harness", 1); return; }
    const char *cn = harness_canonical_name(&t->s->cfg, raw);
    if (!cn) { tui_add_notice(t, "unknown harness (try /harness list)", 1); return; }
    if (scope && !strcmp(scope, "session")) {
        if (agent_set_harness(t->s, cn) != 0) { tui_add_notice(t, "failed to switch harness", 2); return; }
        char msg[128]; snprintf(msg, sizeof(msg), "harness: %s (session)", cn);
        if (as_toast) tui_set_toast(t, msg); else tui_add_notice(t, msg, 0);
    } else {
        bool pr = scope && !strcmp(scope, "project");
        tui_set_cfg(t, "harness", cn, !pr, pr, NULL);
    }
}

void tui_exec_harness_cmd(TuiState *t, char *arg) {
    if (!t || !t->s) return;
    char local[1024];
    snprintf(local, sizeof(local), "%s", arg ? arg : "");
    trim_ascii(local);
    bool so = tui_strip_flag(local, "--session");
    bool pr = tui_strip_flag(local, "--project");
    bool us = tui_strip_flag(local, "--user");
    if ((so && pr) || (so && us) || (pr && us)) {
        tui_add_notice(t, "use only one of --session, --project, or --user", 1);
        return;
    }
    if (!local[0]) {
        open_harness_picker_scope(t, so ? "session" : pr ? "project" : "user");
        return;
    }
    if (!strcmp(local, "list") || !strcmp(local, "doctor")) {
        const HarnessConfig *list[64];
        size_t n = harness_list_configs(&t->s->cfg, list, 64);
        const char *act = active_harness_name(t);
        Buf b;
        buf_init(&b);
        for (size_t i = 0; i < n; i++) {
            char det[PATH_MAX] = "";
            bool ok = harness_probe(list[i], det, sizeof(det));
            bool is_act = list[i]->name && !strcmp(list[i]->name, act);
            buf_printf(&b, "%c %-12s %-10s %-7s %s\n", is_act ? '*' : ' ',
                       list[i]->name ? list[i]->name : "",
                       list[i]->protocol ? list[i]->protocol : "native",
                       ok ? "ready" : "missing", det);
        }
        buf_puts(&b, "\nUse /harness <name> [--session|--project|--user] to switch.\n");
        buf_puts(&b, "bscode harness init <name> \xc2\xb7 /docs harnesses\n");
        tui_open_text_modal(t, !strcmp(local, "doctor") ? "Harness doctor" : "Harnesses", b.data ? b.data : "");
        buf_free(&b);
        return;
    }
    apply_harness_choice(t, local, so ? "session" : pr ? "project" : "user", false);
}

void tui_exec_harness_picker(TuiState *t, const char *act_arg, const char *val) {
    if (!t || !t->s || !val || !*val) return;
    if (!strcmp(val, "__toggle_scope")) {
        tui_open_harness_picker(t, !act_arg || strcmp(act_arg, "session") != 0);
        return;
    }
    apply_harness_choice(t, val, act_arg, true);
}

/* ---------- Reasoning Placement & Toggle ---------- */

static bool is_concrete_reasoning(int m) {
    return m >= REASONING_COLLAPSED && m <= REASONING_HIDDEN;
}

ReasoningMode tui_effective_reasoning(const TuiState *t) {
    if (t && is_concrete_reasoning(t->reasoning_override))
        return (ReasoningMode)t->reasoning_override;
    if (t && t->s && is_concrete_reasoning(t->s->harness_reasoning))
        return (ReasoningMode)t->s->harness_reasoning;
    if (t && t->s) {
        if (!t->s->cfg.show_thinking) return REASONING_HIDDEN;
        if (t->s->cfg.reasoning_display && t->s->cfg.reasoning_display[0]) {
            bool ok = false;
            uint8_t m = harness_parse_reasoning(t->s->cfg.reasoning_display, false, &ok);
            if (ok && is_concrete_reasoning(m)) return (ReasoningMode)m;
        }
    }
    return REASONING_COLLAPSED;
}

static const Entry *find_active_thought(const TuiState *t) {
    if (!t || !t->busy) return NULL;
    for (size_t i = t->n_entries; i > 0; i--) {
        const Entry *e = &t->entries[i - 1];
        if (e->kind == ENT_USER) break;
        if (e->kind == ENT_THOUGHT && e->text.len > 0 && e->text.data) return e;
    }
    return NULL;
}

static const char *utf8_tail_slice(const char *s, size_t len, size_t max_bytes) {
    if (!s || len <= max_bytes) return s ? s : "";
    const char *p = s + (len - max_bytes);
    const char *end = s + len;
    while (p < end && ((unsigned char)*p & 0xC0) == 0x80) p++;
    return p;
}

int tui_reasoning_drawer_height(const TuiState *t, int rem) {
    if (!t || t->modal.type != MODAL_NONE || tui_effective_reasoning(t) != REASONING_DRAWER ||
        !find_active_thought(t) || rem < 7)
        return 0;
    return rem >= 10 ? 5 : 4;
}

void tui_render_reasoning_drawer(TuiState *t, Buf *b, int y, int h) {
    if (!t || !b || h < 3) return;
    const Entry *th = find_active_thought(t);
    if (!th) return;
    char title[96];
    snprintf(title, sizeof(title), " \xe2\x9c\xbb Reasoning \xc2\xb7 %zuB \xc2\xb7 ctrl+e ", th->text.len);
    tui_draw_box_titled(b, 1, y, t->cols, h, C_PBORDER, -1, title, C_DARK5);
    int iw = t->cols - 4;
    if (iw < 4) return;
    const char *tail = utf8_tail_slice(th->text.data, th->text.len, 1024);
    TuiRLines rl = {0};
    tui_wrap_plain(&rl, "", "", tail, iw, C_DARK5, C_BG, false, false, true);
    int body = h - 2;
    size_t start = rl.len > (size_t)body ? rl.len - (size_t)body : 0;
    for (int i = 0; i < body && start + (size_t)i < rl.len; i++)
        tui_render_md_line(b, y + 1 + i, 3, iw, &rl.lines[start + (size_t)i]);
    tui_rlines_free(&rl);
}

void tui_append_reasoning_status(const TuiState *t, char *ptitle, size_t cap) {
    if (!t || !ptitle || !cap || !t->busy || t->cols < 56 ||
        tui_effective_reasoning(t) != REASONING_STATUS)
        return;
    const Entry *th = find_active_thought(t);
    if (!th || !th->text.len || !th->text.data) return;
    int max_sn = t->cols - 36;
    if (max_sn > 48) max_sn = 48;
    if (max_sn < 8) return;
    const char *tail = utf8_tail_slice(th->text.data, th->text.len, 96);
    size_t tlen = th->text.len - (size_t)(tail - th->text.data);
    while (tlen > 0 && isspace((unsigned char)tail[0])) { tail++; tlen--; }
    while (tlen > 0 && isspace((unsigned char)tail[tlen - 1])) tlen--;
    if (!tlen) return;
    Buf sn;
    buf_init(&sn);
    tui_sanitize_oneline(tail, tlen, &sn, 128);
    while (sn.len > 0 && isspace((unsigned char)sn.data[sn.len - 1])) sn.data[--sn.len] = '\0';
    if (sn.len > 0) {
        const char *st = sn.data;
        size_t cols = tui_utf8_cols(st, sn.len);
        while (cols > (size_t)max_sn && *st) { st += tui_utf8_next(st, (size_t)(sn.data + sn.len - st), 0); cols--; }
        size_t slen = (size_t)(sn.data + sn.len - st);
        size_t plen = strlen(ptitle);
        size_t base = (plen > 0 && ptitle[plen - 1] == ' ') ? plen - 1 : plen;
        const char *sep = " \xc2\xb7 \xe2\x9c\xbb ";
        size_t sepl = strlen(sep);
        if (slen > 0 && base + sepl + 2 < cap) {
            size_t avail = cap - base - sepl - 2;
            size_t copy = slen <= avail ? slen : avail;
            while (copy > 0 && copy < slen && ((unsigned char)st[copy] & 0xC0) == 0x80) copy--;
            if (copy > 0) {
                memcpy(ptitle + base, sep, sepl);
                memcpy(ptitle + base + sepl, st, copy);
                ptitle[base + sepl + copy] = ' ';
                ptitle[base + sepl + copy + 1] = '\0';
            }
        }
    }
    buf_free(&sn);
}

void tui_toggle_thinking(TuiState *t) {
    t->expand_thinking = !t->expand_thinking;
    for (size_t i = 0; i < t->n_entries; i++)
        if (t->entries[i].kind == ENT_THOUGHT) t->entries[i].expanded = false;
    ReasoningMode rm = tui_effective_reasoning(t);
    if (rm == REASONING_EXPANDED)
        tui_set_toast(t, t->expand_thinking ? "thinking collapsed" : "thinking expanded");
    else if (rm == REASONING_COLLAPSED)
        tui_set_toast(t, t->expand_thinking ? "thinking expanded" : "thinking collapsed");
    else if (t->expand_thinking)
        tui_set_toast(t, "thinking inline shown");
    else {
        char msg[64];
        snprintf(msg, sizeof(msg), "thinking -> %s", harness_reasoning_name((uint8_t)rm));
        tui_set_toast(t, msg);
    }
}

static void open_reasoning_picker_scope(TuiState *t, const char *scope) {
    bool so = scope && !strcmp(scope, "session");
    bool pr = scope && !strcmp(scope, "project");
    const char *title = so ? "Reasoning (this session)" : pr ? "Reasoning (project)" : "Reasoning (user)";
    const char *scope_lbl = so ? "Scope: this session only  (switch to user)"
                               : pr ? "Scope: project (.bs/config.json)  (switch to session)"
                                    : "Scope: user (~/.bs/config.json)  (switch to session)";
    tui_open_picker(t, ACT_REASONING, title, "Where reasoning appears \xc2\xb7 Enter applies \xc2\xb7 Esc cancels", false);
    snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
    tui_modal_add_item(&t->modal, scope_lbl, "__toggle_scope", "Enter toggles", false);

    static const struct { ReasoningMode mode; const char *name, *desc; } OPTS[] = {
        { REASONING_COLLAPSED, "collapsed", "inline collapsible block in chat (default)" },
        { REASONING_EXPANDED,  "expanded",  "inline expanded live in chat" },
        { REASONING_STATUS,    "status",    "live 1-line snippet in running prompt title" },
        { REASONING_DRAWER,    "drawer",    "compact live drawer above prompt" },
        { REASONING_HIDDEN,    "hidden",    "hide reasoning in UI" },
    };
    ReasoningMode eff = tui_effective_reasoning(t);
    size_t sel_idx = 0;
    for (size_t i = 0; i < sizeof(OPTS) / sizeof(OPTS[0]); i++) {
        char lbl[48];
        bool is_eff = (OPTS[i].mode == eff);
        snprintf(lbl, sizeof(lbl), "%s %s", is_eff ? "*" : " ", OPTS[i].name);
        if (is_eff) sel_idx = t->modal.n_items;
        tui_modal_add_item(&t->modal, lbl, OPTS[i].name, OPTS[i].desc, false);
    }
    if (so)
        tui_modal_add_item(&t->modal, "  inherit", "inherit", "clear session override (use harness/config)", false);
    t->modal.pick_idx = sel_idx;
}

static void apply_reasoning_choice(TuiState *t, const char *raw, const char *scope, bool as_toast) {
    bool so = scope && !strcmp(scope, "session");
    bool pr = scope && !strcmp(scope, "project");
    bool ok = false;
    uint8_t rm = harness_parse_reasoning(raw, so, &ok);
    if (!ok) {
        tui_add_notice(t, "unknown reasoning mode (collapsed|expanded|status|drawer|hidden)", 1);
        return;
    }
    if (so) {
        t->reasoning_override = rm;
        t->expand_thinking = false;
        char msg[128];
        snprintf(msg, sizeof(msg), "reasoning -> %s (session)", harness_reasoning_name(rm));
        if (as_toast) tui_set_toast(t, msg); else tui_add_notice(t, msg, 0);
    } else {
        t->reasoning_override = REASONING_INHERIT;
        t->expand_thinking = false;
        tui_set_cfg(t, "reasoning_display", harness_reasoning_name(rm), !pr, pr, NULL);
    }
}

void tui_exec_reasoning_cmd(TuiState *t, char *arg) {
    if (!t || !t->s) return;
    char local[256];
    snprintf(local, sizeof(local), "%s", arg ? arg : "");
    trim_ascii(local);
    bool so = tui_strip_flag(local, "--session");
    bool pr = tui_strip_flag(local, "--project");
    bool us = tui_strip_flag(local, "--user");
    if ((so && pr) || (so && us) || (pr && us)) {
        tui_add_notice(t, "use only one of --session, --project, or --user", 1);
        return;
    }
    const char *scope = so ? "session" : pr ? "project" : "user";
    if (!local[0]) {
        open_reasoning_picker_scope(t, scope);
        return;
    }
    apply_reasoning_choice(t, local, scope, false);
}

void tui_exec_reasoning_picker(TuiState *t, const char *act_arg, const char *val) {
    if (!t || !t->s || !val || !*val) return;
    if (!strcmp(val, "__toggle_scope")) {
        open_reasoning_picker_scope(t, (!act_arg || strcmp(act_arg, "session") != 0) ? "session" : "user");
        return;
    }
    apply_reasoning_choice(t, val, act_arg, true);
}

/* ---------- Per-Harness LoRA Adapter Picker & Command ---------- */

static void open_lora_picker_scope(TuiState *t, const char *scope) {
    bool so = scope && !strcmp(scope, "session");
    bool pr = scope && !strcmp(scope, "project");
    const char *hn = active_harness_name(t);
    char title[128], body[256], root[192], seen[32][64];
    size_t n_seen = 0;
    snprintf(title, sizeof(title), so ? "LoRA for %s (session)" : pr ? "LoRA for %s (project)" : "LoRA for %s (user)", hn);
    snprintf(body, sizeof(body), "Active: %s \xc2\xb7 type custom adapter + Enter \xc2\xb7 Esc cancels", t->s->active_lora[0] ? t->s->active_lora : "none");
    const char *scope_lbl = so ? "Scope: this session only  (switch to user)"
                               : pr ? "Scope: project (.bs/config.json)  (switch to session)"
                                    : "Scope: user (~/.bs/config.json)  (switch to session)";
    tui_open_picker(t, ACT_LORA, title, body, false);
    t->modal.searchable = true;
    snprintf(t->modal.act_arg, sizeof(t->modal.act_arg), "%s", so ? "session" : pr ? "project" : "user");
    tui_modal_add_item(&t->modal, scope_lbl, "__toggle_scope", "Enter toggles", false);
    tui_modal_add_item(&t->modal, !t->s->active_lora[0] ? "* none" : "  none", "none", "force raw base model", false);
    tui_modal_add_item(&t->modal, "  inherit", "inherit", so ? "clear session override" : "clear saved override", false);

    (void)bs_model_base_root(&t->s->cfg, t->s->provider, t->s->model, root, sizeof(root));
    size_t rlen = strlen(root), sel_idx = 1;
    const ProviderConfig *pc = config_find_provider(&t->s->cfg, t->s->provider);
    for (size_t i = 0; pc && rlen > 0 && i < pc->n_models && n_seen < 32; i++) {
        const char *m = pc->models[i];
        if (!m || strncmp(m, root, rlen) != 0 || (m[rlen] != ':' && m[rlen] != '+') || !m[rlen + 1]) continue;
        const char *ad = m + rlen + 1;
        if (!strcasecmp(ad, "free") || !strcasecmp(ad, "nitro") || !strcasecmp(ad, "floor") || !strcasecmp(ad, "exacto") || !strcasecmp(ad, "online")) continue;
        bool dup = false;
        for (size_t j = 0; j < n_seen; j++) if (!strcmp(seen[j], ad)) { dup = true; break; }
        if (dup) continue;
        snprintf(seen[n_seen++], sizeof(seen[0]), "%s", ad);
        char lbl[80], hint[220];
        bool is_act = t->s->active_lora[0] && !strcmp(t->s->active_lora, ad);
        snprintf(lbl, sizeof(lbl), "%s %.63s", is_act ? "*" : " ", ad);
        snprintf(hint, sizeof(hint), "%s", m);
        if (is_act) sel_idx = t->modal.n_items;
        tui_modal_add_item(&t->modal, lbl, ad, hint, false);
    }
    t->modal.pick_idx = sel_idx;
}

static void apply_lora_choice(TuiState *t, const char *raw, const char *scope, bool as_toast) {
    if (t->busy) { tui_add_notice(t, "stop the current turn before switching lora", 1); return; }
    if (!bs_lora_valid(raw)) { tui_add_notice(t, "invalid lora adapter name", 1); return; }
    AgentSession *s = t->s;
    const char *cn = active_harness_name(t);
    bool so = scope && !strcmp(scope, "session");
    bool pr = scope && !strcmp(scope, "project");
    bool clr = !raw || !*raw || !strcasecmp(raw, "inherit") || !strcasecmp(raw, "clear");
    if (so) {
        if (clr) s->lora_override[0] = '\0';
        else snprintf(s->lora_override, sizeof(s->lora_override), "%s", !strcasecmp(raw, "off") ? "none" : raw);
    } else if (pr) {
        if (bs_harness_save_lora_project(s->tctx.cwd, cn, raw) != 0) { tui_add_notice(t, "failed to save project lora", 2); return; }
        if (clr) {
            BsConfig ucfg; config_load(&ucfg, s->tctx.cwd, false);
            const char *um = bs_harness_find_lora_map(&ucfg, cn);
            (void)bs_harness_set_lora_map(&s->cfg, cn, um ? um : "");
            config_free(&ucfg);
        } else (void)bs_harness_set_lora_map(&s->cfg, cn, raw);
        s->lora_override[0] = '\0';
    } else {
        if (bs_harness_set_lora_map(&s->cfg, cn, raw) != 0 || config_save_user(&s->cfg) != 0) { tui_add_notice(t, "failed to save user lora", 2); return; }
        s->lora_override[0] = '\0';
    }
    bs_harness_cache_ui(s);
    harness_on_config_change(s);
    char disp[260], msg[384];
    tui_format_model_label(&s->cfg, s->provider, s->effective_model[0] ? s->effective_model : s->model, s->variant, disp, sizeof(disp));
    snprintf(msg, sizeof(msg), "lora (%s, %s) -> %s (%s)", cn, so ? "session" : pr ? "project" : "user", s->active_lora[0] ? s->active_lora : "none", disp);
    if (as_toast) tui_set_toast(t, msg); else tui_add_notice(t, msg, 0);
}

void tui_exec_lora_cmd(TuiState *t, char *arg) {
    if (!t || !t->s) return;
    char local[256];
    snprintf(local, sizeof(local), "%s", arg ? arg : "");
    trim_ascii(local);
    bool so = tui_strip_flag(local, "--session");
    bool pr = tui_strip_flag(local, "--project");
    bool us = tui_strip_flag(local, "--user");
    if ((so && pr) || (so && us) || (pr && us)) {
        tui_add_notice(t, "use only one of --session, --project, or --user", 1);
        return;
    }
    const char *scope = so ? "session" : pr ? "project" : "user";
    if (!local[0]) { open_lora_picker_scope(t, scope); return; }
    apply_lora_choice(t, local, scope, false);
}

void tui_exec_lora_picker(TuiState *t, const char *act_arg, const char *val) {
    if (!t || !t->s || !val || !*val) return;
    if (!strcmp(val, "__toggle_scope")) {
        open_lora_picker_scope(t, (!act_arg || strcmp(act_arg, "session") != 0) ? "session" : "user");
        return;
    }
    apply_lora_choice(t, val, act_arg, true);
}

static volatile sig_atomic_t g_pty_winch = 0;
static void pty_on_winch(int sig) { (void)sig; g_pty_winch = 1; }
static bool pty_clip_cb(const char *d, size_t l, void *ctx) { (void)ctx; return tui_copy_local_clipboard(d, l); }
static void osc52_flush(Osc52Filter *f, Buf *out) { if (f->raw.len) buf_push(out, f->raw.data, f->raw.len); buf_clear(&f->raw); f->st = 0; f->pfx = 0; }
static void osc52_done(Osc52Filter *f, Buf *out, bool (*on_clip)(const char *, size_t, void *), void *ctx) {
    size_t trim = (f->st == 4) ? 2 : 1, end = f->raw.len > trim ? f->raw.len - trim : 0; bool ok = false;
    const char *p1 = (const char *)memchr(f->raw.data, ';', end), *p2 = p1 ? (const char *)memchr(p1 + 1, ';', end - (size_t)(p1 + 1 - f->raw.data)) : NULL;
    if (p2) { size_t off = (size_t)(p2 + 1 - f->raw.data); Buf dec; buf_init(&dec); if (end > off && b64_decode(p2 + 1, end - off, &dec) && dec.len > 0 && on_clip) ok = on_clip(dec.data, dec.len, ctx); buf_free(&dec); }
    if (!ok) buf_push(out, f->raw.data, f->raw.len);
    buf_clear(&f->raw); f->st = 0; f->pfx = 0;
}
void bs_osc52_filter_feed(Osc52Filter *f, const uint8_t *in, size_t n, Buf *out, bool (*on_clip)(const char *, size_t, void *), void *ctx) {
    if (!f || !out) return;
    for (size_t i = 0; i < n; ) {
        unsigned char c = in[i++];
        if (f->st == 0) { if (c == 0x1b) { f->st = 1; buf_clear(&f->raw); buf_push_c(&f->raw, 0x1b); } else buf_push_c(out, (char)c); }
        else if (f->st == 1) { if (c == ']') { f->st = 2; f->pfx = 0; buf_push_c(&f->raw, ']'); } else { osc52_flush(f, out); i--; } }
        else if (f->st == 2) {
            bool m = (f->pfx == 0) ? (c == '5') : (f->pfx == 1) ? (c == '2') : (f->pfx == 2) ? (c == ';') : (c == ';' || (f->pfx < 7 && c && strchr("cps01234567", c)));
            if (!m) { osc52_flush(f, out); i--; } else { buf_push_c(&f->raw, (char)c); if (f->pfx >= 3 && c == ';') f->st = 3; else f->pfx++; }
        } else if (f->st == 3) {
            if (c == 0x07) { buf_push_c(&f->raw, 0x07); osc52_done(f, out, on_clip, ctx); }
            else if (c == 0x1b) { buf_push_c(&f->raw, 0x1b); f->st = 4; }
            else if (f->raw.len >= 196608) { osc52_flush(f, out); buf_push_c(out, (char)c); } else buf_push_c(&f->raw, (char)c);
        } else if (c == '\\') { buf_push_c(&f->raw, '\\'); osc52_done(f, out, on_clip, ctx); } else { osc52_flush(f, out); i--; }
    }
}
int bs_remote_ssh_pty(char *const argv[]) {
    int mfd = posix_openpt(O_RDWR | O_NOCTTY); if (mfd < 0 || grantpt(mfd) != 0 || unlockpt(mfd) != 0) { if (mfd >= 0) close(mfd); execvp("ssh", argv); return 127; }
    const char *sn = ptsname(mfd); int sfd = sn ? open(sn, O_RDWR | O_NOCTTY) : -1; if (sfd < 0) { close(mfd); execvp("ssh", argv); return 127; }
    fcntl(mfd, F_SETFD, FD_CLOEXEC); fcntl(sfd, F_SETFD, FD_CLOEXEC);
    struct termios orig_tio, raw; bool tio_ok = (tcgetattr(STDIN_FILENO, &orig_tio) == 0); struct winsize ws;
    if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) ioctl(sfd, TIOCSWINSZ, &ws);
    if (tio_ok) { raw = orig_tio; cfmakeraw(&raw); tcsetattr(STDIN_FILENO, TCSANOW, &raw); }
    struct sigaction sa, osa; memset(&sa, 0, sizeof(sa)); sa.sa_handler = pty_on_winch; sigaction(SIGWINCH, &sa, &osa); g_pty_winch = 0;
    pid_t pid = fork(); if (pid < 0) { sigaction(SIGWINCH, &osa, NULL); if (tio_ok) tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio); close(sfd); close(mfd); execvp("ssh", argv); return 127; }
    if (pid == 0) { sigaction(SIGWINCH, &osa, NULL); setsid(); ioctl(sfd, TIOCSCTTY, 0); dup2(sfd, 0); dup2(sfd, 1); dup2(sfd, 2); close(sfd); close(mfd); execvp("ssh", argv); _exit(127); }
    close(sfd); Osc52Filter flt = {0}; Buf out; buf_init(&out); bool in_open = true; uint8_t rb[8192];
    for (;;) {
        if (g_pty_winch) { g_pty_winch = 0; if (ioctl(STDIN_FILENO, TIOCGWINSZ, &ws) == 0) ioctl(mfd, TIOCSWINSZ, &ws); }
        struct pollfd pf[2] = { { .fd = mfd, .events = POLLIN }, { .fd = in_open ? STDIN_FILENO : -1, .events = POLLIN } };
        if (poll(pf, 2, 200) < 0) { if (errno == EINTR) continue; break; }
        if (in_open && (pf[1].revents & (POLLIN | POLLHUP | POLLERR))) { ssize_t r = read(STDIN_FILENO, rb, sizeof(rb)); if (r > 0) tui_write_all(mfd, (const char *)rb, (size_t)r); else if (r == 0 || errno != EINTR) in_open = false; }
        if (pf[0].revents & (POLLIN | POLLHUP | POLLERR)) { ssize_t r = read(mfd, rb, sizeof(rb)); if (r > 0) { buf_clear(&out); bs_osc52_filter_feed(&flt, rb, (size_t)r, &out, pty_clip_cb, NULL); if (out.len) tui_write_all(STDOUT_FILENO, out.data, out.len); } else if (r == 0 || errno != EINTR) break; }
    }
    buf_clear(&out); osc52_flush(&flt, &out); if (out.len) tui_write_all(STDOUT_FILENO, out.data, out.len);
    buf_free(&flt.raw); buf_free(&out); close(mfd); sigaction(SIGWINCH, &osa, NULL); if (tio_ok) tcsetattr(STDIN_FILENO, TCSANOW, &orig_tio);
    int wstatus = 0; while (waitpid(pid, &wstatus, 0) < 0 && errno == EINTR) {} return WIFEXITED(wstatus) ? WEXITSTATUS(wstatus) : (WIFSIGNALED(wstatus) ? 128 + WTERMSIG(wstatus) : 1);
}
