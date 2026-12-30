#include "bs_agent.h"

/* ---------- Render Line Buffers & Plain Wrapping ---------- */

void tui_rlines_reserve(TuiRLines *rl, size_t extra) {
    if (rl->len + extra <= rl->cap) return;
    size_t ncap = rl->cap ? rl->cap * 2 : 64;
    while (ncap < rl->len + extra) ncap *= 2;
    MdLine *nl = (MdLine *)realloc(rl->lines, ncap * sizeof(MdLine));
    if (!nl) abort();
    rl->lines = nl; rl->cap = ncap;
}

static void tui_rlines_push_plain_take(TuiRLines *rl, Buf *ln, int fg, int bg, bool hb, bool bd, bool it) {
    tui_rlines_reserve(rl, 1);
    size_t len = 0; char *txt = buf_take(ln, &len);
    MdSpan *sp = (MdSpan *)malloc(sizeof(MdSpan)); if (!sp) abort();
    *sp = (MdSpan){txt, len, fg, bg, hb, bd, it, false, false, 0};
    rl->lines[rl->len++] = (MdLine){sp, 1, 1, bg, hb};
}

void tui_rlines_push_plain(TuiRLines *rl, const char *txt, int fg, int bg, bool hb, bool bd, bool it) {
    tui_rlines_reserve(rl, 1);
    const char *s = txt ? txt : "";
    MdSpan *sp = (MdSpan *)malloc(sizeof(MdSpan)); if (!sp) abort();
    *sp = (MdSpan){bs_strdup(s), strlen(s), fg, bg, hb, bd, it, false, false, 0};
    rl->lines[rl->len++] = (MdLine){sp, 1, 1, bg, hb};
}

bool tui_copy_chat_selection(TuiState *t) {
    if (!t || !t->csel_active || t->cols < 2) return false;
    TuiRLines cl = {0}; tui_build_transcript(t, t->cols - 1, &cl);
    Buf sel; buf_init(&sel);
    md_extract_lines_sel(&cl, t->csel_l0, t->csel_c0, t->csel_l1, t->csel_c1, &sel);
    tui_rlines_free(&cl);
    bool ok = (sel.len > 0);
    if (ok) { tui_copy_to_clipboard(sel.data, sel.len); char msg[64]; snprintf(msg, sizeof(msg), "copied %zu chars", tui_utf8_cols(sel.data, sel.len)); tui_set_toast(t, msg); }
    buf_free(&sel); return ok;
}

void tui_wrap_plain(TuiRLines *rl, const char *p1, const char *p2, const char *text,
                    int w, int fg, int bg, bool hb, bool bd, bool it) {
    if (!rl) return;
    const char *pfx1 = p1 ? p1 : "", *pfx2 = p2 ? p2 : "";
    int pc1 = (int)tui_utf8_cols(pfx1, strlen(pfx1)), pc2 = (int)tui_utf8_cols(pfx2, strlen(pfx2));
    int cw = w - (pc1 > pc2 ? pc1 : pc2);
    if (cw < 4) cw = 4;
    const char *p = text ? text : "";
    bool first = true;
    do {
        const char *nl = strchr(p, '\n');
        size_t slen = nl ? (size_t)(nl - p) : strlen(p), off = 0;
        do {
            size_t end = off;
            for (int cols = 0; end < slen && cols < cw; cols++) end = tui_utf8_next(p, slen, end);
            if (end < slen) {
                size_t sp = end;
                while (sp > off && p[sp - 1] != ' ') sp = tui_utf8_prev(p, sp);
                if (sp > off) end = sp;
            }
            Buf ln; buf_init(&ln);
            buf_puts(&ln, first ? pfx1 : pfx2);
            buf_push(&ln, p + off, end - off);
            tui_rlines_push_plain_take(rl, &ln, fg, bg, hb, bd, it);
            first = false; off = end;
            while (off < slen && p[off] == ' ') off++;
        } while (off < slen);
        p = nl ? nl + 1 : p + slen;
    } while (*p);
}

/* ---------- Transcript Rendering ---------- */

static void clone_md_lines(TuiRLines *rl, const MdLines *ml) {
    if (!ml->len) return;
    tui_rlines_reserve(rl, ml->len);
    for (size_t i = 0; i < ml->len; i++) {
        const MdLine *src = &ml->lines[i];
        MdLine dst = {NULL, src->n_spans, src->n_spans, src->line_bg, src->has_line_bg};
        if (src->n_spans) {
            dst.spans = (MdSpan *)malloc(src->n_spans * sizeof(MdSpan));
            if (!dst.spans) abort();
            for (size_t j = 0; j < src->n_spans; j++) {
                dst.spans[j] = src->spans[j];
                dst.spans[j].text = md_xstrndup(src->spans[j].text ? src->spans[j].text : "", src->spans[j].len);
            }
        }
        rl->lines[rl->len++] = dst;
    }
}

static void append_md_lines(TuiRLines *rl, Entry *e, int w, int sbg, bool sel) {
    const char *txt = e->text.data ? e->text.data : "";
    if (!*txt && e->open) {
        MdLines ml = {0};
        md_render("...", w, "\xe2\x97\x8f ", "  ", C_TEAL, C_FG, sbg, sel, sel, &ml);
        if (ml.len > 0) {
            tui_rlines_reserve(rl, ml.len);
            memcpy(&rl->lines[rl->len], ml.lines, ml.len * sizeof(MdLine));
            rl->len += ml.len;
        }
        free(ml.lines);
        return;
    }
    if (!e->cached_valid || e->cached_len != e->text.len ||
        e->cached_w != w || e->cached_sbg != sbg || e->cached_sel != sel) {
        md_lines_free(&e->cached_md);
        md_render(txt, w, "\xe2\x97\x8f ", "  ", C_TEAL, C_FG, sbg, sel, sel, &e->cached_md);
        e->cached_len = e->text.len; e->cached_w = w; e->cached_sbg = sbg; e->cached_sel = sel; e->cached_valid = true;
    }
    clone_md_lines(rl, &e->cached_md);
}

static void render_tool_entry(const TuiState *t, const Entry *e, int w, int sbg, bool sel, TuiRLines *rl) {
    const char *txt = e->text.data ? e->text.data : "";
    bool open = t->expand_all || e->expanded;
    char hd[340];
    snprintf(hd, sizeof(hd), "%s %s %s",
             e->running ? TUI_SPIN[t->tick % 10] : (e->ok ? "\xe2\x9c\x93" : "\xe2\x9c\x97"),
             e->name, e->summary);
    tui_wrap_plain(rl, "", "  ", hd, w, e->ok ? C_GREEN : C_RED, sbg, sel, true, false);
    if (!*txt) return;

    size_t ml = open ? 4096 : (e->ok ? 1 : 3), ln = 0, tl = 0;
    Buf one; buf_init(&one);
    for (const char *p = txt; *p; ) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        if (ln < ml) {
            bool del = len > 0 && p[0] == '-' && (len < 3 || strncmp(p, "---", 3) != 0);
            bool ins = len > 0 && p[0] == '+' && (len < 3 || strncmp(p, "+++", 3) != 0);
            buf_clear(&one); buf_push(&one, p, len);
            tui_wrap_plain(rl, ln == 0 ? "  \xe2\x8e\xbf " : "    ", "    ",
                           one.data ? one.data : "", w, del ? C_RED : ins ? C_GREEN : C_COMMENT,
                           del ? C_DEL_BG : ins ? C_INS_BG : sbg, del || ins || sel, false, false);
        }
        ln++; tl++; p = nl ? nl + 1 : p + len;
    }
    buf_free(&one);
    if (tl > ml) {
        char mr[96];
        snprintf(mr, sizeof(mr), "    ... %zu more lines (ctrl+o / Enter)", tl - ml);
        tui_rlines_push_plain(rl, mr, C_DARK3, sbg, sel, false, false);
    }
}

static void render_plan_entry(const char *txt, int w, int sbg, bool sel, TuiRLines *rl) {
    tui_rlines_push_plain(rl, "\xe2\x98\xb0 Plan", C_PLAN, sbg, sel, true, false);
    Arena a; arena_init(&a, 2048);
    Json *arr = json_parse(&a, txt, strlen(txt), NULL, 0);
    if (arr && arr->kind == J_ARR) {
        for (size_t k = 0; k < arr->u.arr.len; k++) {
            const char *st = json_str(arr->u.arr.items[k], "status", "pending");
            const char *ct = json_str(arr->u.arr.items[k], "content", "");
            const char *pfx = !strcmp(st, "completed") ? "  [x] " : !strcmp(st, "in_progress") ? "  [~] " : "  [ ] ";
            int fg = !strcmp(st, "completed") ? C_COMMENT : C_FG_DARK;
            tui_wrap_plain(rl, pfx, "      ", ct, w, fg, sbg, sel, false, false);
        }
    }
    arena_free(&a);
}

static void render_entry_lines(TuiState *t, Entry *e, int w, int sbg, bool sel, ReasoningMode rm, TuiRLines *rl, bool *tog) {
    const char *txt = e->text.data ? e->text.data : "";
    if (e->kind == ENT_USER) tui_wrap_plain(rl, " \xe2\x9d\xaf ", "   ", txt, w, C_FG, sel ? C_PB_ACT : C_BG_HL, true, false, false);
    else if (e->kind == ENT_ASST) append_md_lines(rl, e, w, sbg, sel);
    else if (e->kind == ENT_THOUGHT) {
        bool open = t->expand_all || ((rm == REASONING_EXPANDED ? !t->expand_thinking : t->expand_thinking) != (bool)e->expanded);
        *tog = (*txt != '\0');
        if (!open) {
            char m[128]; snprintf(m, sizeof(m), "%s %s (%zu bytes)  ctrl+e to expand", e->open ? TUI_SPIN[t->tick % 10] : "\xe2\x9c\xbb", e->open ? "Thinking..." : "Thought", e->text.len);
            tui_rlines_push_plain(rl, m, C_DARK5, sbg, sel, false, true);
        } else { tui_rlines_push_plain(rl, "\xe2\x9c\xbb Thinking", C_DARK5, sbg, sel, false, true); tui_wrap_plain(rl, "  ", "  ", txt, w, C_DARK5, sbg, sel, false, true); }
    } else if (e->kind == ENT_TOOL) { *tog = (*txt != '\0'); render_tool_entry(t, e, w, sbg, sel, rl); }
    else if (e->kind == ENT_SUBAGENT) tui_render_subagent_card(t, e, w, sbg, sel, rl);
    else if (e->kind == ENT_PLAN) render_plan_entry(txt, w, sbg, sel, rl);
    else if (e->kind == ENT_NOTICE) tui_wrap_plain(rl, e->level == 2 ? "\xe2\x9c\x97 " : e->level == 1 ? "! " : "\xc2\xb7 ", "  ", txt, w, e->level == 2 ? C_RED : e->level == 1 ? C_YELLOW : C_DARK5, sbg, sel, false, false);
    else tui_wrap_plain(rl, "", "", txt, w, C_COMMENT, sbg, sel, false, false);
}

void tui_build_transcript(TuiState *t, int w, TuiRLines *rl) {
    if (!t || !rl) return;
    ReasoningMode rm = tui_effective_reasoning(t);
    bool hide_th = (rm == REASONING_HIDDEN || rm == REASONING_STATUS || rm == REASONING_DRAWER) && !t->expand_all && !t->expand_thinking;
    t->n_spans = 0;
    for (size_t i = 0; i < t->n_entries; i++) {
        Entry *e = &t->entries[i];
        if (e->kind == ENT_THOUGHT && hide_th) continue;
        bool sel = (t->focus == 1 && t->sel_entry == (int)i), tog = false;
        if (rl->len > 0) tui_rlines_push_plain(rl, "", C_FG, C_BG, false, false, false);
        int start = (int)rl->len, sbg = sel ? C_BG_HL : C_BG;
        render_entry_lines(t, e, w, sbg, sel, rm, rl, &tog);
        if (t->n_spans == t->cap_spans) {
            t->cap_spans = t->cap_spans ? t->cap_spans * 2 : 64;
            t->spans = (BlockSpan *)realloc(t->spans, t->cap_spans * sizeof(BlockSpan));
            if (!t->spans) abort();
        }
        t->spans[t->n_spans++] = (BlockSpan){(int)i, start, (int)rl->len, tog};
    }
}

/* ---------- Command & Argument Dropdown ---------- */

void tui_drop_clear(TuiState *t) {
    if (!t) return;
    for (size_t i = 0; i < t->n_drop; i++) { free(t->drop[i].left); free(t->drop[i].right); free(t->drop[i].value); }
    t->n_drop = 0; t->drop_kind = DROP_NONE; t->drop_wide = false;
    t->drop_title[0] = t->drop_cmd[0] = t->drop_flags[0] = '\0';
}

void tui_drop_push(TuiState *t, const char *left, const char *right, const char *value) {
    if (!t) return;
    DropRow *nd = (DropRow *)realloc(t->drop, (t->n_drop + 1) * sizeof(DropRow));
    if (!nd) abort();
    t->drop = nd;
    t->drop[t->n_drop++] = (DropRow){bs_strdup(left ? left : ""), bs_strdup(right ? right : ""), bs_strdup(value ? value : "")};
}

void tui_format_model_hint(const BsConfig *cfg, const CatalogModel *m, char *out, size_t cap) {
    char cb[24] = "";
    if (m->ctx > 0) tui_fmt_tok((uint64_t)m->ctx, cb, sizeof(cb));
    bool is_loc = is_localhost_provider(cfg, m->provider);
    bool is_or = !strcmp(m->provider ? m->provider : "", "openrouter");
    snprintf(out, cap, "%s%s%s%s%s%s%s", m->provider ? m->provider : "", is_loc ? " \xc2\xb7 local" : "",
             cb[0] ? " \xc2\xb7 " : "", cb, is_or ? (m->paid ? " \xc2\xb7 paid" : " \xc2\xb7 free") : "",
             m->vision ? " \xc2\xb7 vision" : "", m->pdf ? " \xc2\xb7 pdf" : "");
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

static void drop_push_opt(TuiState *t, const char *qbuf, const char *lbl, const char *desc, const char *val) {
    if (!qbuf[0] || tui_tokens_match(lbl, desc, val, qbuf)) tui_drop_push(t, lbl, desc, val);
}

static void drop_push_opt_table(TuiState *t, const char *qbuf, const char *const rows[][2], size_t n) {
    for (size_t i = 0; i < n; i++) drop_push_opt(t, qbuf, rows[i][0], rows[i][1], rows[i][0]);
}

static void set_drop_scope_flags(TuiState *t, const char *cmd, char *qbuf, bool allow_sess, bool allow_proj,
                                 bool *out_so, bool *out_pr) {
    bool so = allow_sess && tui_strip_flag(qbuf, "--session");
    bool pr = allow_proj && !so && tui_strip_flag(qbuf, "--project");
    snprintf(t->drop_cmd, sizeof(t->drop_cmd), "%s", cmd);
    snprintf(t->drop_flags, sizeof(t->drop_flags), "%s%s", so ? "--session " : "", pr ? "--project " : "");
    if (out_so) *out_so = so;
    if (out_pr) *out_pr = pr;
}

static void drop_push_models(TuiState *t, const char *qbuf, bool include_inherit, bool include_fb_presets) {
    if (include_inherit) drop_push_opt(t, qbuf, "inherit", "same as parent model", "inherit");
    if (include_fb_presets) {
        drop_push_opt(t, qbuf, "default", "restore default free chain", "default");
        drop_push_opt(t, qbuf, "none", "disable fallbacks", "none");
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
            char tags[64];
            snprintf(tags, sizeof(tags), "%s %s %s",
                     !strcmp(models[i].provider, "openrouter") ? (models[i].paid ? "paid" : "free") : "",
                     models[i].vision ? "vision" : "", is_loc ? "local localhost" : "");
            bool hit = (pass == 0) ? (strcasecmp(disp, qbuf) == 0 || strcasecmp(id, qbuf) == 0)
                     : (pass == 1) ? (strncasecmp(disp, qbuf, ql) == 0 || (dsl && strncasecmp(dsl + 1, qbuf, ql) == 0) ||
                                      strncasecmp(id, qbuf, ql) == 0 || (sl && strncasecmp(sl + 1, qbuf, ql) == 0))
                     : (tui_tokens_match(disp, id, models[i].provider, qbuf) ||
                        (is_loc && tui_tokens_match(tags, disp, NULL, qbuf)) ||
                        (!is_loc && tui_tokens_match(tags, id, NULL, qbuf)));
            if (!hit) continue;
            used[i] = true;
            char hint[160], val[256];
            tui_format_model_hint(&t->s->cfg, &models[i], hint, sizeof(hint));
            if (is_loc && localhost_disp_unique(&t->s->cfg, models, n_models, disp)) snprintf(val, sizeof(val), "%s", disp);
            else snprintf(val, sizeof(val), "%s:%s", models[i].provider, id);
            tui_drop_push(t, disp, hint, val);
        }
    }
    free(used); catalog_models_free(models, n_models);
}

static void rebuild_arg_dropdown(TuiState *t, const char *cmd, char *qbuf) {
    bool so = false, pr = false;
    if (!strcmp(cmd, "/model")) {
        set_drop_scope_flags(t, cmd, qbuf, true, false, &so, NULL);
        drop_push_models(t, qbuf, false, false);
        t->drop_kind = DROP_ARG; t->drop_wide = true;
        snprintf(t->drop_title, sizeof(t->drop_title), " Models (%zu match%s%s) ", t->n_drop, t->n_drop == 1 ? "" : "es", so ? " \xc2\xb7 session" : "");
    } else if (!strcmp(cmd, "/subagents")) {
        set_drop_scope_flags(t, cmd, qbuf, true, true, NULL, NULL);
        for (size_t i = 0; i < t->s->cfg.n_subagent_model_opts; i++) {
            const SubagentOption *o = &t->s->cfg.subagent_model_opts[i];
            if (o->model && *o->model) drop_push_opt(t, qbuf, (o->name && *o->name) ? o->name : o->model, o->note ? o->note : o->model, o->model);
        }
        drop_push_models(t, qbuf, true, false);
        t->drop_kind = DROP_ARG; t->drop_wide = true;
        snprintf(t->drop_title, sizeof(t->drop_title), " Subagent model (%zu match%s) ", t->n_drop, t->n_drop == 1 ? "" : "es");
    } else if (!strcmp(cmd, "/fallback")) {
        set_drop_scope_flags(t, cmd, qbuf, true, true, NULL, NULL);
        drop_push_models(t, qbuf, false, true);
        t->drop_kind = DROP_ARG; t->drop_wide = true;
        snprintf(t->drop_title, sizeof(t->drop_title), " Fallback models (%zu match%s) ", t->n_drop, t->n_drop == 1 ? "" : "es");
    } else if (!strcmp(cmd, "/effort") || !strcmp(cmd, "/subagent-effort")) {
        bool sub = !strcmp(cmd, "/subagent-effort");
        set_drop_scope_flags(t, cmd, qbuf, true, sub, &so, &pr);
        char tp[64], tm[160], disp[192], lv[8][16], hint[220];
        if (sub) tui_resolve_subagent_target(t->s, tp, sizeof(tp), tm, sizeof(tm));
        else { snprintf(tp, sizeof(tp), "%s", t->s->provider); snprintf(tm, sizeof(tm), "%s", t->s->model); }
        size_t nl = model_reasoning_levels(&t->s->cfg, tp, tm, lv, 8);
        display_model_id(&t->s->cfg, tp, tm, "", disp, sizeof(disp));
        snprintf(hint, sizeof(hint), nl == 0 ? "%s (no configurable levels)" : "effort for %s", disp);
        drop_push_opt(t, qbuf, sub ? "inherit" : "default", sub ? "same as parent effort" : hint, sub ? "inherit" : "default");
        for (size_t i = 0; i < nl; i++) drop_push_opt(t, qbuf, lv[i], hint, lv[i]);
        t->drop_kind = DROP_ARG;
        snprintf(t->drop_title, sizeof(t->drop_title), " %s (%.56s)%s ", sub ? "Subagent effort" : "Effort", disp,
                 so ? " \xc2\xb7 session" : pr ? " \xc2\xb7 project" : "");
    } else if (!strcmp(cmd, "/mode")) {
        set_drop_scope_flags(t, cmd, qbuf, true, false, &so, NULL);
        static const char *const ms[5][2] = {{"ask","asks before edits"},{"plan","read-only"},{"auto","workspace-write"},{"dont-ask","declines asks"},{"always-approve","no sandbox"}};
        for (int i = 0; i < 5; i++) if (t->s->cfg.plan_mode || strcmp(ms[i][0], "plan") != 0) drop_push_opt(t, qbuf, ms[i][0], ms[i][1], ms[i][0]);
        t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Mode%s ", so ? " (session)" : "");
    } else if (!strcmp(cmd, "/provider")) {
        set_drop_scope_flags(t, cmd, qbuf, false, false, NULL, NULL);
        drop_push_opt(t, qbuf, "openrouter", "OpenRouter API", "openrouter");
        for (size_t i = 0; i < t->s->cfg.n_providers; i++) {
            const ProviderConfig *pc = &t->s->cfg.providers[i];
            drop_push_opt(t, qbuf, pc->name, pc->base_url ? pc->base_url : "", pc->name);
        }
        t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Provider ");
    } else if (!strcmp(cmd, "/sync")) {
        set_drop_scope_flags(t, cmd, qbuf, false, false, NULL, NULL);
        for (size_t i = 0; i < t->s->cfg.n_peers; i++) {
            const PeerConfig *peer = &t->s->cfg.peers[i];
            drop_push_opt(t, qbuf, peer->name, peer->peerd_url ? peer->peerd_url : (peer->ssh ? peer->ssh : "peer"), peer->name);
        }
        static const char *const sy[3][2] = {{"--pull","pull sessions from peers"},{"--push","push sessions to peers"},{"--cwd","sync current project only"}};
        drop_push_opt_table(t, qbuf, sy, 3);
        t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Sync ");
    } else if (!strcmp(cmd, "/remote")) {
        set_drop_scope_flags(t, cmd, qbuf, false, false, NULL, NULL);
        char eh[128], ch[128]; tui_host_names(&t->s->cfg, eh, ch);
        bool is_rem = eh[0] && ch[0] && strcasecmp(eh, ch) != 0, ch_seen = !is_rem;
        if (eh[0]) drop_push_opt(t, qbuf, eh, is_rem ? "active \xc2\xb7 remote (running here)" : "active \xc2\xb7 local (this computer)", eh);
        for (size_t i = 0; i < t->s->cfg.n_peers; i++) {
            const PeerConfig *peer = &t->s->cfg.peers[i];
            if (eh[0] && !strcasecmp(peer->name, eh)) continue;
            bool is_cl = ch[0] && !strcasecmp(peer->name, ch); if (is_cl) ch_seen = true;
            const char *h = is_cl ? "local (this computer)" : (peer->peerd_url ? peer->peerd_url : (peer->ssh ? peer->ssh : "peer"));
            drop_push_opt(t, qbuf, peer->name, h, peer->name);
        }
        if (!ch_seen && ch[0]) drop_push_opt(t, qbuf, ch, "local (this computer)", ch);
        t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), " Remote host ");
    } else {
        static const char *const vs[4][2] = {{"off","no variant suffix"},{"nitro","throughput priority"},{"floor","lowest price"},{"exacto","tool-calling accuracy"}};
        static const char *const ma[8][2] = {{"5","default per chat (5)"},{"1","solo (no subagents)"},{"2","up to 2 agents"},{"4","up to 4 agents"},{"8","up to 8 agents"},{"total 20","mac/local limit (20)"},{"total 10","mac/local limit (10)"},{"off","default (0)"}};
        static const char *const mta[5][2] = {{"20","default mac/local limit (20)"},{"10","up to 10 on mac"},{"15","up to 15 on mac"},{"30","up to 30 on mac"},{"off","unlimited (0)"}};
        static const char *const ds[5][2] = {{"readme","project overview"},{"commands","all CLI & slash commands"},{"security","sandbox & privacy"},{"changelog","release notes"},{"credits","upstream credits"}};
        static const char *const ms[2][2] = {{"on","enable mouse wheel & clicks"},{"off","disable mouse capture"}};
        static const char *const im[2][2] = {{"paste","attach from clipboard"},{"clear","remove attachments"}};
        static const struct { const char *cmd, *title; bool s, p; const char *const (*rows)[2]; size_t n; } TBL[] = {
            {"/variant"," Variant ",true,true,vs,4}, {"/max-agents"," Max agents ",true,true,ma,8}, {"/max-total-agents"," Total agents ",false,false,mta,5},
            {"/docs"," Docs ",false,false,ds,5}, {"/mouse"," Mouse ",false,false,ms,2}, {"/image"," Attach ",false,false,im,2},
        };
        for (size_t i = 0; i < sizeof(TBL) / sizeof(TBL[0]); i++) {
            if (!strcmp(cmd, TBL[i].cmd)) {
                set_drop_scope_flags(t, cmd, qbuf, TBL[i].s, TBL[i].p, NULL, NULL);
                drop_push_opt_table(t, qbuf, TBL[i].rows, TBL[i].n);
                t->drop_kind = DROP_ARG; snprintf(t->drop_title, sizeof(t->drop_title), "%s", TBL[i].title);
                break;
            }
        }
    }
}

void tui_rebuild_dropdown(TuiState *t) {
    if (!t) return;
    tui_drop_clear(t);
    const char *p = t->prompt.data ? t->prompt.data : "";
    while (*p == ' ') p++;
    const char *sp = strpbrk(p, " \t");
    if (sp && (*p == '/' || !strncmp(p, "-m ", 3) || !strncmp(p, "-m\t", 3))) {
        char raw_cmd[64], qbuf[256];
        size_t clen = (size_t)(sp - p);
        if (clen >= sizeof(raw_cmd)) clen = sizeof(raw_cmd) - 1;
        memcpy(raw_cmd, p, clen); raw_cmd[clen] = '\0';
        snprintf(qbuf, sizeof(qbuf), "%s", sp + 1); trim_ascii(qbuf);
        rebuild_arg_dropdown(t, tui_canonical_cmd(raw_cmd), qbuf);
    } else if (*p == '/' && !strchr(p, ' ') && !strchr(p + 1, '/')) {
        char low[64]; snprintf(low, sizeof(low), "%s", p);
        for (size_t i = 0; low[i]; i++) low[i] = (char)tolower((unsigned char)low[i]);
        size_t low_len = strlen(low);
        for (int pass = 0; pass < 3; pass++) {
            for (size_t i = 0; i < TUI_N_COMMANDS; i++) {
                const char *nm = TUI_COMMANDS[i].name;
                bool m = (pass == 0) ? !strcmp(nm, low)
                       : (pass == 1) ? (!strncmp(nm, low, low_len) && strcmp(nm, low) != 0)
                       : (low[1] && strncmp(nm, low, low_len) != 0 &&
                          (strstr(nm + 1, low + 1) || strstr(TUI_COMMANDS[i].desc, low + 1)));
                if (m) tui_drop_push(t, nm, TUI_COMMANDS[i].desc, nm);
            }
        }
        t->drop_kind = DROP_CMD; snprintf(t->drop_title, sizeof(t->drop_title), " Commands ");
    }
    if (t->drop_idx >= t->n_drop) t->drop_idx = 0;
}

/* ---------- Prompt Layout ---------- */

void tui_prompt_layout_free(PromptLayout *pl) { if (pl) { free(pl->rows); memset(pl, 0, sizeof(*pl)); } }

static void prompt_layout_push(PromptLayout *pl, size_t sb, size_t eb, int ncols, bool hard_end) {
    if (pl->n_rows == pl->cap_rows) {
        pl->cap_rows = pl->cap_rows ? pl->cap_rows * 2 : 8;
        PromptRow *nr = (PromptRow *)realloc(pl->rows, pl->cap_rows * sizeof(PromptRow));
        if (!nr) abort();
        pl->rows = nr;
    }
    pl->rows[pl->n_rows++] = (PromptRow){sb, eb, ncols, hard_end};
}

int tui_prompt_width(const TuiState *t) { int pw = t ? t->cols - 7 : 80; return pw < 8 ? 8 : pw; }

void tui_build_prompt_layout(const char *pin, size_t plen, size_t cursor, int pw, PromptLayout *pl) {
    if (!pl) return;
    memset(pl, 0, sizeof(*pl));
    if (pw < 8) pw = 8;
    if (!pin) plen = 0;
    if (cursor > plen) cursor = plen;
    size_t i = 0; bool has_nl = false;
    do {
        size_t line_end = i;
        while (line_end < plen && pin[line_end] != '\n') line_end++;
        if (i == line_end) {
            prompt_layout_push(pl, i, i, 0, true);
            if (cursor == i) { pl->crow = pl->n_rows - 1; pl->ccol = 0; }
        } else {
            for (size_t off = i; off < line_end; ) {
                size_t end = off; int cols = 0;
                while (end < line_end && cols < pw) { end = tui_utf8_next(pin, line_end, end); cols++; }
                if (end < line_end) {
                    size_t sp = end;
                    while (sp > off && pin[sp - 1] != ' ') sp = tui_utf8_prev(pin, sp);
                    if (sp > off) end = sp;
                    cols = (int)tui_utf8_cols(pin + off, end - off);
                }
                bool hard_end = (end == line_end);
                prompt_layout_push(pl, off, end, cols, hard_end);
                if (cursor >= off && (cursor < end || (hard_end && cursor == end))) {
                    pl->crow = pl->n_rows - 1;
                    pl->ccol = (int)tui_utf8_cols(pin + off, cursor - off);
                }
                off = end;
            }
        }
        has_nl = (line_end < plen && pin[line_end] == '\n');
        i = has_nl ? line_end + 1 : line_end;
    } while (has_nl);
}

size_t tui_prompt_byte_at_row_col(const char *pin, const PromptLayout *pl, size_t target_row, int target_col) {
    if (!pl || !pl->n_rows) return 0;
    if (target_row >= pl->n_rows) target_row = pl->n_rows - 1;
    if (target_col < 0) target_col = 0;
    const PromptRow *r = &pl->rows[target_row];
    if (!pin) return r->start_b;
    size_t limit = r->is_hard_end ? r->end_b : (r->end_b > r->start_b ? tui_utf8_prev(pin, r->end_b) : r->end_b);
    size_t b = r->start_b;
    for (int col = 0; b < limit && col < target_col; col++) b = tui_utf8_next(pin, r->end_b, b);
    return b;
}
