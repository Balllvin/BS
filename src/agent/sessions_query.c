#include "bs_agent.h"

static bool ci_has(const char *hay, const char *needle) { return (!needle || !*needle) ? true : (hay && bs_fast_memmem_ci(hay, strlen(hay), needle, strlen(needle))); }

void bs_sess_utf8_copy_trunc(char *dst, size_t cap, const char *src, size_t max_chars) {
    if (!dst || !cap) return;
    if (!src) { dst[0] = '\0'; return; }
    const unsigned char *s = (const unsigned char *)src; size_t out_i = 0;
    for (size_t chars = 0; *s && chars < max_chars; chars++) {
        size_t cl = (*s < 0x80) ? 1 : ((*s & 0xE0) == 0xC0) ? 2 : ((*s & 0xF0) == 0xE0) ? 3 : ((*s & 0xF8) == 0xF0) ? 4 : 1;
        for (size_t k = 1; k < cl; k++) if ((s[k] & 0xC0) != 0x80) { cl = k; break; }
        if (out_i + cl >= cap) break;
        memcpy(dst + out_i, s, cl); out_i += cl; s += cl;
    }
    dst[out_i] = '\0';
}

static bool is_internal_user_msg(const char *s) {
    if (!s) return true;
    while (*s && isspace((unsigned char)*s)) s++;
    if (!*s || !strncmp(s, "<system-reminder>", 17) || !strncmp(s, "[Subagent #", 11) || !strncmp(s, "[auto-recovery]", 15)) return true;
    size_t n = strlen(s);
    while (n > 0 && isspace((unsigned char)s[n - 1])) n--;
    return n == 9 && !memcmp(s, "Continue.", 9);
}

static void copy_clean_oneline(char *dst, size_t cap, const char *src, size_t max_chars) {
    if (!dst || !cap) return;
    if (!src) { dst[0] = '\0'; return; }
    const unsigned char *s = (const unsigned char *)src; size_t out_i = 0, chars = 0; bool pend_sp = false;
    while (*s && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) s++;
    while (*s && chars < max_chars) {
        if (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') { pend_sp = true; s++; continue; }
        size_t cl = (*s < 0x80) ? 1 : ((*s & 0xE0) == 0xC0) ? 2 : ((*s & 0xF0) == 0xE0) ? 3 : ((*s & 0xF8) == 0xF0) ? 4 : 1;
        for (size_t k = 1; k < cl; k++) if ((s[k] & 0xC0) != 0x80) { cl = k; break; }
        size_t sp = pend_sp ? 1 : 0;
        if (out_i + sp + cl >= cap || chars + sp + 1 > max_chars) break;
        if (sp) { dst[out_i++] = ' '; chars++; pend_sp = false; }
        memcpy(dst + out_i, s, cl); out_i += cl; s += cl; chars++;
    }
    dst[out_i] = '\0';
}

void bs_sess_text_of_json(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    for (size_t i = 0; c->kind == J_ARR && i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i]; const char *tp = json_str(it, "type", "");
        if (!strcmp(tp, "text") || !strcmp(tp, "input_text") || !strcmp(tp, "output_text")) {
            const Json *t = json_get(it, "text");
            if (t && t->kind == J_STR && t->u.str.s) { if (out->len) buf_push_c(out, '\n'); buf_push(out, t->u.str.s, t->u.str.len); }
        }
    }
}

typedef struct { char *file_path; char file_name[64]; uint64_t mtime_ms, size; } SessionCand;
typedef struct { SessionCand *items; size_t len, cap; bool bounded; } CandHeap;

static void heap_sift(SessionCand *a, size_t n, size_t i, bool up) {
    while (!up || i > 0) {
        size_t t = i;
        if (up) { size_t p = (i - 1) / 2; if (a[p].mtime_ms <= a[i].mtime_ms) break; t = p; }
        else { size_t l = 2 * i + 1, r = 2 * i + 2; if (l < n && a[l].mtime_ms < a[t].mtime_ms) t = l; if (r < n && a[r].mtime_ms < a[t].mtime_ms) t = r; if (t == i) break; }
        SessionCand tmp = a[i]; a[i] = a[t]; a[t] = tmp; i = t;
    }
}
static void heap_push(CandHeap *h, const char *path, const char *fname, uint64_t mtime, uint64_t sz) {
    SessionCand *c = NULL;
    if (h->bounded && h->len == h->cap) {
        if (mtime <= h->items[0].mtime_ms) return;
        free(h->items[0].file_path); c = &h->items[0];
    } else {
        if (h->len == h->cap) {
            size_t nc = h->cap ? h->cap * 2 : 64; SessionCand *ni = realloc(h->items, nc * sizeof(*ni));
            if (!ni) return;
            h->items = ni; h->cap = nc;
        }
        c = &h->items[h->len++];
    }
    c->file_path = bs_strdup(path); snprintf(c->file_name, sizeof(c->file_name), "%s", fname);
    c->mtime_ms = mtime; c->size = sz;
    if (h->bounded) heap_sift(h->items, h->len, (size_t)(c - h->items), c != &h->items[0]);
}
static int cmp_cand_desc(const void *pa, const void *pb) { const SessionCand *a = (const SessionCand *)pa, *b = (const SessionCand *)pb; return (a->mtime_ms < b->mtime_ms) - (a->mtime_ms > b->mtime_ms); }

static bool scan_project_cb(const char *proj_dir, void *ctx) {
    struct stat pst; if (stat(proj_dir, &pst) != 0 || !S_ISDIR(pst.st_mode)) return true;
    DIR *dp = opendir(proj_dir); if (!dp) return true;
    Buf sdir, lpath; buf_init(&sdir); buf_init(&lpath);
    for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
        if (de->d_name[0] == '.') continue;
        buf_clear(&sdir); buf_printf(&sdir, "%s/%s", proj_dir, de->d_name);
        struct stat dst, fst; char fname[64];
        if (stat(sdir.data, &dst) == 0 && S_ISDIR(dst.st_mode) &&
            bs_sess_find_best_log(sdir.data, &lpath, fname, sizeof(fname)) &&
            stat(lpath.data, &fst) == 0 && S_ISREG(fst.st_mode))
            heap_push((CandHeap *)ctx, lpath.data, fname, bs_sess_stat_mtime_ms(&fst), (uint64_t)fst.st_size);
    }
    buf_free(&sdir); buf_free(&lpath); closedir(dp); return true;
}

typedef struct { SessionMeta *m; char event_title[256]; Arena a; Buf txt; } MetaStreamCtx;
static int summarize_event_cb(const char *line, size_t len, void *vctx) {
    MetaStreamCtx *sc = (MetaStreamCtx *)vctx;
    bool mt = len < 2048 && memmem(line, len, "\"turn/end\"", 10) != NULL;
    bool mti = len < 4096 && memmem(line, len, "\"session/title\"", 15) != NULL;
    bool mu = !sc->m->first_prompt[0] && (memmem(line, len, "\"user/message\"", 14) || memmem(line, len, "\"message/add\"", 13));
    if (!mt && !mti && !mu) return 0;
    arena_reset(&sc->a); Json *ev = json_parse(&sc->a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL;
    if (data && !strcmp(tp, "session/title")) {
        const char *t = json_str(data, "title", "");
        if (*t) bs_sess_utf8_copy_trunc(sc->event_title, sizeof(sc->event_title), t, 200);
    } else if (data && !strcmp(tp, "turn/end")) {
        if (!strcmp(json_str(json_get(data, "reason"), "kind", ""), "completed")) sc->m->turns++;
    } else if (data && !strcmp(tp, "user/message") && !sc->m->first_prompt[0] &&
               !strcmp(json_str(json_get(data, "source"), "kind", ""), "user")) {
        buf_clear(&sc->txt); bs_sess_text_of_json(json_get(data, "content"), &sc->txt);
        if (sc->txt.data && sc->txt.len > 0 && !is_internal_user_msg(sc->txt.data))
            copy_clean_oneline(sc->m->first_prompt, sizeof(sc->m->first_prompt), sc->txt.data, 160);
    }
    return 0;
}
Json *bs_sess_load_titles_obj(Arena *a) { BsPaths p; bs_paths_get(&p); return json_parse_file_obj(a, p.session_titles, 4 * 1024 * 1024); }

bool bs_sess_build_meta_from_cand(const char *file_path, const char *file_name, uint64_t mtime_ms,
                                  uint64_t size, const Json *titles_obj, SessionMeta *out) {
    memset(out, 0, sizeof(*out));
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    if (session_read_header(file_path, &a, &hdr) < 0) { arena_free(&a); return false; }
    const char *id = json_str(hdr, "id", ""); const Json *ps = json_get(hdr, "parentSession");
    if (!*id || !strcmp(json_str(hdr, "origin", ""), "subagent") || (ps && ps->kind != J_NULL)) { arena_free(&a); return false; }
    snprintf(out->id, sizeof(out->id), "%s", id); snprintf(out->cwd, sizeof(out->cwd), "%s", json_str(hdr, "cwd", ""));
    snprintf(out->file, sizeof(out->file), "%s", file_path); snprintf(out->file_name, sizeof(out->file_name), "%s", file_name);
    out->mtime_ms = mtime_ms; out->size = size; arena_free(&a);

    MetaStreamCtx sc = { .m = out }; arena_init(&sc.a, 2048); buf_init(&sc.txt);
    (void)session_stream_events(file_path, summarize_event_cb, &sc);
    arena_free(&sc.a); buf_free(&sc.txt);
    const char *ct = titles_obj ? json_str(titles_obj, out->id, "") : "";
    if (*ct) bs_sess_utf8_copy_trunc(out->title, sizeof(out->title), ct, 200);
    else if (out->first_prompt[0]) copy_clean_oneline(out->title, sizeof(out->title), out->first_prompt, 80);
    else if (sc.event_title[0]) snprintf(out->title, sizeof(out->title), "%s", sc.event_title);
    else snprintf(out->title, sizeof(out->title), "(untitled)");
    return true;
}

int session_list(const char *filter_cwd, bool all_projects, size_t limit, SessionMeta **out_items, size_t *out_n) {
    if (!out_items || !out_n) return -1;
    *out_items = NULL; *out_n = 0;
    char root[PATH_MAX], cwdbuf[PATH_MAX]; sessions_root(root, sizeof(root));
    const char *cwd = all_projects ? NULL : ((filter_cwd && *filter_cwd) ? filter_cwd : (getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : "."));
    Arena ta; arena_init(&ta, 4096); Json *titles_obj = bs_sess_load_titles_obj(&ta);
    SessionMeta *res = NULL; size_t count = 0;
    for (int pass = 0; pass < 2; pass++) {
        CandHeap heap = {0};
        if (limit > 0 && pass == 0) {
            if (limit > (SIZE_MAX - 16) / 2) { arena_free(&ta); return -1; }
            heap.bounded = true; heap.cap = limit * 2 + 16;
            if (!(heap.items = calloc(heap.cap, sizeof(*heap.items)))) { arena_free(&ta); return -1; }
        }
        bs_sess_each_project_dir(root, cwd, scan_project_cb, &heap);
        if (heap.len == 0) { free(heap.items); arena_free(&ta); return 0; }
        qsort(heap.items, heap.len, sizeof(*heap.items), cmp_cand_desc);
        size_t out_cap = (limit > 0 && limit < heap.len) ? limit : heap.len;
        count = 0; res = calloc(out_cap, sizeof(*res));
        for (size_t i = 0; res && i < heap.len && (limit == 0 || count < limit); i++) {
            SessionMeta meta;
            if (bs_sess_build_meta_from_cand(heap.items[i].file_path, heap.items[i].file_name,
                                             heap.items[i].mtime_ms, heap.items[i].size, titles_obj, &meta)) res[count++] = meta;
        }
        bool capped = (pass == 0 && limit > 0 && count < limit && heap.bounded && heap.len == heap.cap);
        for (size_t i = 0; i < heap.len; i++) free(heap.items[i].file_path);
        free(heap.items);
        if (!res) { arena_free(&ta); return -1; }
        if (!capped) break;
        free(res); res = NULL;
    }
    arena_free(&ta); *out_items = count ? res : (free(res), NULL); *out_n = count;
    return 0;
}

typedef struct { const char *id; char *out_dir; size_t cap; bool hit; } FindIdCtx;
static bool find_id_cb(const char *proj_dir, void *vctx) {
    FindIdCtx *fc = (FindIdCtx *)vctx; struct stat st;
    int wn = snprintf(fc->out_dir, fc->cap, "%s/%s", proj_dir, fc->id);
    if (wn > 0 && (size_t)wn < fc->cap && stat(fc->out_dir, &st) == 0 && S_ISDIR(st.st_mode)) { fc->hit = true; return false; }
    return true;
}
bool bs_sess_find_dir_by_id(const char *id, const char *cwd, char *out_dir, size_t cap) {
    if (!bs_sess_valid_id(id)) return false;
    char root[PATH_MAX]; sessions_root(root, sizeof(root));
    FindIdCtx fc = { id, out_dir, cap, false };
    bs_sess_each_project_dir(root, (cwd && *cwd) ? cwd : NULL, find_id_cb, &fc);
    return fc.hit;
}

typedef struct { const char *needle; size_t nlen; bool hit; Arena a; Buf txt; } SearchCtx;
static int event_search_cb(const char *line, size_t len, void *vctx) {
    SearchCtx *sc = (SearchCtx *)vctx;
    if (sc->nlen && !bs_fast_memmem_ci(line, len, sc->needle, sc->nlen)) return 0;
    arena_reset(&sc->a); Json *ev = json_parse(&sc->a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL, *content = NULL;
    if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(data, "source"), "kind", ""), "user")) content = json_get(data, "content");
    else if (!strcmp(tp, "assistant/message")) content = json_get(json_get(data, "message"), "content");
    if (content) {
        buf_clear(&sc->txt); bs_sess_text_of_json(content, &sc->txt);
        if (sc->txt.data && bs_fast_memmem_ci(sc->txt.data, sc->txt.len, sc->needle, sc->nlen)) sc->hit = true;
    }
    return sc->hit ? 1 : 0;
}
static int match_session_in_list(const SessionMeta *all, size_t n, const char *q) {
    if (!all || !n || !q || !*q) return -1;
    size_t qlen = strlen(q); int found_idx = -1, best_tier = 5;
    for (size_t i = 0; i < n; i++) {
        int t = !strcmp(all[i].id, q) ? 0 : !strncmp(all[i].id, q, qlen) ? 1 : !strcasecmp(all[i].title, q) ? 2
              : !strncasecmp(all[i].title, q, qlen) ? 3 : (ci_has(all[i].title, q) || ci_has(all[i].first_prompt, q)) ? 4 : 5;
        if (t < best_tier) { best_tier = t; found_idx = (int)i; if (t == 0) break; }
    }
    if (found_idx < 0) {
        Buf hay; buf_init(&hay);
        for (size_t i = 0; i < n && found_idx < 0; i++) {
            buf_clear(&hay); buf_printf(&hay, "%s %s", all[i].title, all[i].first_prompt);
            char *wcopy = bs_strdup(q), *sp = NULL; bool all_ok = true;
            for (char *tok = strtok_r(wcopy, " \t\r\n", &sp); tok; tok = strtok_r(NULL, " \t\r\n", &sp))
                if (!ci_has(hay.data, tok)) { all_ok = false; break; }
            free(wcopy); if (all_ok) found_idx = (int)i;
        }
        buf_free(&hay);
    }
    if (found_idx < 0) {
        SearchCtx sc = { .needle = q, .nlen = qlen }; arena_init(&sc.a, 2048); buf_init(&sc.txt);
        for (size_t i = 0; i < n && found_idx < 0; i++) {
            sc.hit = false; (void)session_stream_events(all[i].file, event_search_cb, &sc);
            if (sc.hit) found_idx = (int)i;
        }
        arena_free(&sc.a); buf_free(&sc.txt);
    }
    return found_idx;
}
int session_find(const char *query, const char *cwd, SessionMeta *out) {
    if (!query || !out) return -1;
    char *q = bs_strdup(query); if (!q) return -1;
    trim_ascii(q); if (!*q) { free(q); return -1; }
    if (!strcmp(q, "last")) {
        free(q); SessionMeta *items = NULL; size_t n = 0;
        int rc = (session_list(cwd, cwd == NULL, 1, &items, &n) == 0 && n > 0) ? (*out = items[0], 0) : -1;
        free(items); return rc;
    }
    char dir[PATH_MAX];
    if (bs_sess_find_dir_by_id(q, cwd, dir, sizeof(dir)) || (cwd && *cwd && bs_sess_find_dir_by_id(q, NULL, dir, sizeof(dir)))) {
        Buf lpath; buf_init(&lpath); char fname[64]; struct stat st; bool ok = false;
        if (bs_sess_find_best_log(dir, &lpath, fname, sizeof(fname)) && stat(lpath.data, &st) == 0) {
            Arena ta; arena_init(&ta, 4096);
            ok = bs_sess_build_meta_from_cand(lpath.data, fname, bs_sess_stat_mtime_ms(&st),
                                              (uint64_t)st.st_size, bs_sess_load_titles_obj(&ta), out);
            arena_free(&ta);
        }
        buf_free(&lpath); if (ok) { free(q); return 0; }
    }
    SessionMeta *all = NULL; size_t n = 0; int found_idx = -1;
    if (session_list(cwd, cwd == NULL, 0, &all, &n) == 0 && n > 0) found_idx = match_session_in_list(all, n, q);
    if (found_idx < 0 && cwd && *cwd) {
        free(all); all = NULL; n = 0;
        if (session_list(NULL, true, 0, &all, &n) == 0 && n > 0) found_idx = match_session_in_list(all, n, q);
    }
    if (found_idx >= 0) *out = all[found_idx];
    free(all); free(q); return found_idx >= 0 ? 0 : -1;
}

typedef struct {
    const char *q, *pre_q, *role, *sid, *title, *scope_lbl;
    size_t qlen, pre_qlen, limit, n_matches, total_scanned, msg_idx, min_idx, max_idx;
    int64_t around_index;
    bool track_tail, saw_compact;
    uint64_t seen_hashes[50];
    Buf *matches_buf, last_line, txt, think;
    Arena a;
} MsgSearchCtx;

static uint64_t fnv1a_role_text(const char *role, const char *txt, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (const char *p = role; p && *p; p++) h = (h ^ (unsigned char)*p) * 1099511628211ULL;
    h = (h ^ 0xFFU) * 1099511628211ULL;
    for (size_t i = 0; i < len; i++) h = (h ^ (unsigned char)txt[i]) * 1099511628211ULL;
    return h;
}
static void extract_assistant_parts(const Json *content, const Json *tcs, const char *rc_str, Buf *text_out, Buf *think_out) {
    if (rc_str && *rc_str) buf_puts(think_out, rc_str);
    if (content && content->kind == J_STR && content->u.str.s) buf_push(text_out, content->u.str.s, content->u.str.len);
    for (size_t i = 0; content && content->kind == J_ARR && i < content->u.arr.len; i++) {
        const Json *it = content->u.arr.items[i]; const char *ct = json_str(it, "type", "");
        if (!strcmp(ct, "text") || !strcmp(ct, "input_text") || !strcmp(ct, "output_text")) {
            const char *t = json_str(it, "text", NULL);
            if (t && *t) { if (text_out->len) buf_push_c(text_out, '\n'); buf_puts(text_out, t); }
        } else if (!strcmp(ct, "thinking") && !(rc_str && *rc_str)) {
            const char *th = json_str(it, "thinking", json_str(it, "text", NULL));
            if (th && *th) { if (think_out->len) buf_push_c(think_out, '\n'); buf_puts(think_out, th); }
        } else if (!strcmp(ct, "toolCall") || !strcmp(ct, "tool_call")) {
            const char *nm = json_str(it, "name", json_str(it, "toolName", ""));
            const Json *av = json_get(it, "arguments"); if (!av) av = json_get(it, "input");
            if (*nm) {
                if (text_out->len) buf_push_c(text_out, '\n');
                buf_printf(text_out, "[tool_call: %s ", nm);
                if (av && av->kind == J_STR) buf_puts(text_out, av->u.str.s); else if (av) json_write(text_out, av);
                buf_push_c(text_out, ']');
            }
        }
    }
    for (size_t i = 0; tcs && tcs->kind == J_ARR && i < tcs->u.arr.len; i++) {
        const Json *fn = json_get(tcs->u.arr.items[i], "function"); const char *nm = json_str(fn, "name", "");
        if (*nm) { if (text_out->len) buf_push_c(text_out, '\n'); buf_printf(text_out, "[tool_call: %s %s]", nm, json_str(fn, "arguments", "")); }
    }
}
static void emit_search_match(MsgSearchCtx *sc, size_t idx, const char *role, const char *tcid, const Buf *body, bool check_dedup) {
    if (sc->n_matches >= sc->limit || !body || !body->len) return;
    uint64_t h = fnv1a_role_text(role, body->data, body->len);
    if (check_dedup) for (size_t i = 0; i < sc->n_matches; i++) if (sc->seen_hashes[i] == h) return;
    sc->seen_hashes[sc->n_matches] = h;
    Buf snip; buf_init(&snip);
    size_t max_b = sc->around_index >= 0 ? 4000 : 600, st = 0;
    if (sc->around_index < 0 && sc->qlen > 0 && body->len > max_b) {
        const char *hit = bs_memmem_ci(body->data, body->len, sc->q, sc->qlen);
        size_t pos = hit ? (size_t)(hit - body->data) : 0;
        st = pos > 200 ? pos - 200 : 0;
        while (st > 0 && st < body->len && ((unsigned char)body->data[st] & 0xC0U) == 0x80U) st++;
    }
    size_t take = bs_utf8_trunc_len(body->data + st, max_b);
    if (st > 0) buf_puts(&snip, "...");
    buf_push(&snip, body->data + st, take);
    if (st + take < body->len) buf_puts(&snip, sc->around_index >= 0 ? "\n..." : "...");
    if (sc->n_matches > 0) buf_push_c(sc->matches_buf, ',');
    sc->n_matches++; buf_push_c(sc->matches_buf, '{');
    bs_jkv_str(sc->matches_buf, false, "session_id", sc->sid ? sc->sid : "");
    if (sc->title && *sc->title) bs_jkv_str(sc->matches_buf, true, "title", sc->title);
    bs_jkv_str(sc->matches_buf, true, "scope", sc->scope_lbl);
    buf_printf(sc->matches_buf, ",\"index\":%zu", idx); bs_jkv_str(sc->matches_buf, true, "role", role);
    if (tcid && *tcid) bs_jkv_str(sc->matches_buf, true, "tool_call_id", tcid);
    bs_jkv_str(sc->matches_buf, true, "content", snip.data ? snip.data : "");
    buf_push_c(sc->matches_buf, '}'); buf_free(&snip);
}
static bool extract_event_fields(const Json *ev, Buf *txt, Buf *think, const char **role_out, const char **tcid_out) {
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *d = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL;
    *tcid_out = ""; if (!d) return false;
    if (!strcmp(tp, "user/message")) {
        const Json *c = json_get(d, "content"); if (!c) c = json_get(json_get(d, "message"), "content");
        bs_sess_text_of_json(c, txt); *role_out = "user"; return true;
    }
    if (!strcmp(tp, "assistant/message")) {
        const Json *m = json_get(d, "message"); if (!m) m = d;
        extract_assistant_parts(json_get(m, "content"), NULL, json_str(m, "reasoning_content", NULL), txt, think);
        *role_out = "assistant"; return true;
    }
    if (!strcmp(tp, "tool/result")) {
        const Json *m = json_get(d, "message"); if (!m) m = d;
        bs_sess_text_of_json(json_get(m, "content"), txt);
        *tcid_out = json_str(m, "toolCallId", json_str(m, "tool_call_id", "")); *role_out = "tool"; return true;
    }
    if (!strcmp(tp, "session/compact")) { buf_puts(txt, json_str(d, "summary", "")); *role_out = "compact"; return true; }
    return false;
}
static void match_and_emit(MsgSearchCtx *sc, size_t idx, const char *role, const char *tcid, const Buf *txt, const Buf *think, bool check_dedup) {
    bool is_asst = !strcmp(role, "assistant");
    if (is_asst && !strcmp(sc->role, "thinking")) {
        if (think->len && (!sc->qlen || bs_fast_memmem_ci(think->data, think->len, sc->q, sc->qlen)))
            emit_search_match(sc, idx, "thinking", "", think, check_dedup);
    } else if (is_asst && (!strcmp(sc->role, "assistant") || !strcmp(sc->role, "any"))) {
        if (sc->around_index >= 0 && !strcmp(sc->role, "any"))
            emit_search_match(sc, idx, txt->len ? "assistant" : "thinking", "", txt->len ? txt : think, check_dedup);
        else if (txt->len && (!sc->qlen || bs_fast_memmem_ci(txt->data, txt->len, sc->q, sc->qlen)))
            emit_search_match(sc, idx, "assistant", "", txt, check_dedup);
        else if (!strcmp(sc->role, "any") && think->len && bs_fast_memmem_ci(think->data, think->len, sc->q, sc->qlen))
            emit_search_match(sc, idx, "thinking", "", think, check_dedup);
    } else if (!is_asst && (!strcmp(sc->role, "any") || !strcmp(sc->role, role))) {
        if (txt->len && (!sc->qlen || bs_fast_memmem_ci(txt->data, txt->len, sc->q, sc->qlen)))
            emit_search_match(sc, idx, role, tcid, txt, check_dedup);
    }
}
static int search_disk_cb(const char *line, size_t len, void *vctx) {
    MsgSearchCtx *sc = (MsgSearchCtx *)vctx;
    bool is_c = memmem(line, len, "\"session/compact\"", 17) != NULL;
    if (!is_c && !memmem(line, len, "\"user/message\"", 14) && !memmem(line, len, "\"assistant/message\"", 19) &&
        !memmem(line, len, "\"tool/result\"", 13)) return 0;
    if (is_c) sc->saw_compact = true;
    size_t idx = sc->msg_idx++; sc->total_scanned++;
    if (sc->track_tail) { buf_clear(&sc->last_line); buf_push(&sc->last_line, line, len); }
    if (sc->around_index >= 0) { if (idx < sc->min_idx || idx > sc->max_idx) return 0; }
    else {
        if (sc->n_matches >= sc->limit) return sc->track_tail ? 0 : 1;
        if (sc->pre_qlen > 0 && !bs_fast_memmem_ci(line, len, sc->pre_q, sc->pre_qlen)) return 0;
    }
    arena_reset(&sc->a); buf_clear(&sc->txt); buf_clear(&sc->think);
    Json *ev = json_parse(&sc->a, line, len, NULL, 0);
    const char *role = "", *tcid = "";
    if (extract_event_fields(ev, &sc->txt, &sc->think, &role, &tcid)) match_and_emit(sc, idx, role, tcid, &sc->txt, &sc->think, false);
    return (!sc->track_tail && sc->n_matches >= sc->limit) ? 1 : 0;
}
static size_t find_mem_tail_start(MsgSearchCtx *sc, char *const *mem, size_t n_mem) {
    if (!sc->last_line.len || !n_mem) return 0;
    arena_reset(&sc->a); buf_clear(&sc->txt); buf_clear(&sc->think);
    Json *ev = json_parse(&sc->a, sc->last_line.data, sc->last_line.len, NULL, 0);
    const char *drole = "", *dtcid = "";
    if (!extract_event_fields(ev, &sc->txt, &sc->think, &drole, &dtcid)) return 0;
    uint64_t dh = fnv1a_role_text(drole, sc->txt.len ? sc->txt.data : sc->think.data, sc->txt.len ? sc->txt.len : sc->think.len);
    for (size_t k = n_mem; k > 0; k--) {
        if (!mem[k - 1]) continue;
        arena_reset(&sc->a); buf_clear(&sc->txt); buf_clear(&sc->think);
        Json *m = json_parse(&sc->a, mem[k - 1], strlen(mem[k - 1]), NULL, 0);
        const char *mr = (m && m->kind == J_OBJ) ? json_str(m, "role", "") : "";
        if (!strcmp(mr, "assistant")) extract_assistant_parts(json_get(m, "content"), json_get(m, "tool_calls"), json_str(m, "reasoning_content", NULL), &sc->txt, &sc->think);
        else bs_sess_text_of_json(json_get(m, "content"), &sc->txt);
        uint64_t mh = fnv1a_role_text(mr, sc->txt.len ? sc->txt.data : sc->think.data, sc->txt.len ? sc->txt.len : sc->think.len);
        if (mh == dh) return k;
    }
    return 0;
}
static void pick_prefilter(const char *q, size_t qlen, const char **out_p, size_t *out_n) {
    *out_p = NULL; *out_n = 0; if (!q || !qlen) return;
    size_t best_s = 0, best_l = 0, cur_s = 0;
    for (size_t i = 0; i <= qlen; i++) {
        unsigned char c = (i < qlen) ? (unsigned char)q[i] : 0;
        if (i == qlen || c < 0x20 || c == '"' || c == '\\') {
            if (i - cur_s > best_l) { best_s = cur_s; best_l = i - cur_s; }
            cur_s = i + 1;
        }
    }
    if (best_l >= 2 || best_l == qlen) { *out_p = q + best_s; *out_n = best_l; }
}

int session_search_messages(const char *cwd, const char *active_session_file, const char *active_session_id,
                            char *const *mem_history, size_t n_mem_history, const char *query,
                            const char *scope, const char *session_filter, const char *role_filter,
                            int64_t around_index, size_t context, size_t limit, bool all_projects, Buf *out_json) {
    if (!out_json) return -1;
    buf_clear(out_json);
    const char *es = (scope && *scope) ? scope : "current", *er = (role_filter && *role_filter) ? role_filter : "any";
    if (strcmp(es, "current") && strcmp(es, "previous") && strcmp(es, "all")) { buf_puts(out_json, "{\"ok\":false,\"error\":\"invalid scope\"}"); return -1; }
    if (strcmp(er, "any") && strcmp(er, "user") && strcmp(er, "assistant") && strcmp(er, "tool") && strcmp(er, "thinking")) { buf_puts(out_json, "{\"ok\":false,\"error\":\"invalid role\"}"); return -1; }
    size_t lim = limit == 0 ? 10 : (limit > 50 ? 50 : limit), qlen = (query && *query) ? strlen(query) : 0;
    const char *q = qlen ? query : NULL;
    Buf matches; buf_init(&matches);
    MsgSearchCtx sc = { .q = q, .qlen = qlen, .role = er, .limit = lim, .around_index = around_index, .matches_buf = &matches };
    pick_prefilter(q, qlen, &sc.pre_q, &sc.pre_qlen);
    if (around_index >= 0) { uint64_t ai = (uint64_t)around_index; sc.min_idx = ai > context ? (size_t)(ai - context) : 0; sc.max_idx = (context > SIZE_MAX - ai) ? SIZE_MAX : (size_t)(ai + context); }
    buf_init(&sc.last_line); buf_init(&sc.txt); buf_init(&sc.think); arena_init(&sc.a, 4096);
    if (!strcmp(es, "current") || !strcmp(es, "all")) {
        sc.sid = active_session_id; sc.title = ""; sc.scope_lbl = "current";
        bool has_file = active_session_file && *active_session_file;
        sc.track_tail = has_file && mem_history && n_mem_history > 0;
        if (has_file) (void)session_stream_events(active_session_file, search_disk_cb, &sc);
        size_t mstart = has_file ? find_mem_tail_start(&sc, mem_history, n_mem_history) : 0;
        bool dedup = has_file && mstart == 0;
        for (size_t i = mstart; i < n_mem_history && sc.n_matches < sc.limit; i++) {
            if (!mem_history[i]) continue;
            size_t idx = sc.msg_idx++; sc.total_scanned++;
            if (around_index >= 0 && (idx < sc.min_idx || idx > sc.max_idx)) continue;
            size_t mlen = strlen(mem_history[i]);
            if (around_index < 0 && sc.pre_qlen > 0 && !bs_fast_memmem_ci(mem_history[i], mlen, sc.pre_q, sc.pre_qlen)) continue;
            arena_reset(&sc.a); buf_clear(&sc.txt); buf_clear(&sc.think);
            Json *m = json_parse(&sc.a, mem_history[i], mlen, NULL, 0);
            const char *mr = (m && m->kind == J_OBJ) ? json_str(m, "role", "") : "";
            if (!strcmp(mr, "assistant")) extract_assistant_parts(json_get(m, "content"), json_get(m, "tool_calls"), json_str(m, "reasoning_content", NULL), &sc.txt, &sc.think);
            else bs_sess_text_of_json(json_get(m, "content"), &sc.txt);
            if (!(dedup && sc.saw_compact && !strcmp(mr, "user") && sc.txt.data && !strncmp(sc.txt.data, "[Compacted context]", 19)))
                match_and_emit(&sc, idx, mr, json_str(m, "tool_call_id", ""), &sc.txt, &sc.think, dedup);
        }
    }
    buf_free(&sc.last_line); sc.track_tail = false;
    if ((!strcmp(es, "previous") || !strcmp(es, "all")) && sc.n_matches < sc.limit) {
        SessionMeta *items = NULL; size_t n = 0;
        if (session_list(cwd, all_projects, 0, &items, &n) == 0 && items) {
            for (size_t i = 0; i < n && sc.n_matches < sc.limit; i++) {
                if (active_session_id && *active_session_id && !strcmp(items[i].id, active_session_id)) continue;
                if (session_filter && *session_filter && !ci_has(items[i].id, session_filter) && !ci_has(items[i].title, session_filter)) continue;
                sc.sid = items[i].id; sc.title = items[i].title; sc.scope_lbl = "previous"; sc.msg_idx = 0;
                (void)session_stream_events(items[i].file, search_disk_cb, &sc);
            }
            free(items);
        }
    }
    buf_free(&sc.txt); buf_free(&sc.think); arena_free(&sc.a);
    buf_printf(out_json, "{\"ok\":true,\"matches\":[%s],\"total_scanned\":%zu}", matches.data ? matches.data : "", sc.total_scanned);
    buf_free(&matches); return 0;
}
