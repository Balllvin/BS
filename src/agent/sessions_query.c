#include "sessions_int.h"

/* ---------- String & JSON Content Helpers ---------- */

void bs_sess_utf8_copy_trunc(char *dst, size_t cap, const char *src, size_t max_chars) {
    if (!dst || cap == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    const unsigned char *s = (const unsigned char *)src;
    size_t out_i = 0;
    for (size_t chars = 0; *s && chars < max_chars; chars++) {
        size_t clen = (*s < 0x80) ? 1 : ((*s & 0xE0) == 0xC0) ? 2 : ((*s & 0xF0) == 0xE0) ? 3 :
                      ((*s & 0xF8) == 0xF0) ? 4 : 1;
        for (size_t k = 1; k < clen; k++) { if ((s[k] & 0xC0) != 0x80) { clen = k; break; } }
        if (out_i + clen >= cap) break;
        memcpy(dst + out_i, s, clen); out_i += clen; s += clen;
    }
    dst[out_i] = '\0';
}

bool bs_sess_ascii_strstr_ci(const char *hay, const char *needle) {
    if (!needle || !*needle) return true;
    if (!hay) return false;
    size_t nlen = strlen(needle);
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nlen && tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) j++;
        if (j == nlen) return true;
    }
    return false;
}

void bs_sess_text_of_json(const Json *c, Buf *out) {
    if (!c) return;
    if (c->kind == J_STR && c->u.str.s) { buf_push(out, c->u.str.s, c->u.str.len); return; }
    for (size_t i = 0; c->kind == J_ARR && i < c->u.arr.len; i++) {
        const Json *it = c->u.arr.items[i];
        if (strcmp(json_str(it, "type", ""), "text") == 0) {
            const Json *t = json_get(it, "text");
            if (t && t->kind == J_STR && t->u.str.s) buf_push(out, t->u.str.s, t->u.str.len);
        }
    }
}

/* ---------- Bounded Min-Heap & Session Listing ---------- */

typedef struct { char *file_path; char file_name[64]; uint64_t mtime_ms; uint64_t size; } SessionCand;
typedef struct { SessionCand *items; size_t len, cap; bool bounded; } CandHeap;

static void heap_sift(SessionCand *a, size_t n, size_t i, bool up) {
    while (!up || i > 0) {
        size_t t = i;
        if (up) { size_t p = (i - 1) / 2; if (a[p].mtime_ms <= a[i].mtime_ms) break; t = p; }
        else {
            size_t l = 2 * i + 1, r = 2 * i + 2;
            if (l < n && a[l].mtime_ms < a[t].mtime_ms) t = l;
            if (r < n && a[r].mtime_ms < a[t].mtime_ms) t = r;
            if (t == i) break;
        }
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

static int cmp_cand_desc(const void *pa, const void *pb) {
    const SessionCand *a = (const SessionCand *)pa, *b = (const SessionCand *)pb;
    return (a->mtime_ms < b->mtime_ms) - (a->mtime_ms > b->mtime_ms);
}

static bool scan_project_cb(const char *proj_dir, void *ctx) {
    struct stat pst;
    if (stat(proj_dir, &pst) != 0 || !S_ISDIR(pst.st_mode)) return true;
    DIR *dp = opendir(proj_dir);
    if (!dp) return true;
    Buf sdir, lpath; buf_init(&sdir); buf_init(&lpath);
    for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
        if (de->d_name[0] == '.') continue;
        buf_clear(&sdir); buf_printf(&sdir, "%s/%s", proj_dir, de->d_name);
        struct stat dst, fst; char fname[64];
        if (stat(sdir.data, &dst) == 0 && S_ISDIR(dst.st_mode) &&
            bs_sess_find_best_log(sdir.data, &lpath, fname, sizeof(fname)) &&
            stat(lpath.data, &fst) == 0 && S_ISREG(fst.st_mode)) {
            heap_push((CandHeap *)ctx, lpath.data, fname, bs_sess_stat_mtime_ms(&fst), (uint64_t)fst.st_size);
        }
    }
    buf_free(&sdir); buf_free(&lpath); closedir(dp);
    return true;
}

typedef struct { SessionMeta *m; char event_title[256]; } MetaStreamCtx;

static int summarize_event_cb(const char *line, size_t len, void *vctx) {
    MetaStreamCtx *sc = (MetaStreamCtx *)vctx;
    bool maybe_turn = len < 2048 && memmem(line, len, "\"turn/end\"", 10) != NULL;
    bool maybe_title = len < 4096 && memmem(line, len, "\"session/title\"", 15) != NULL;
    bool maybe_user = !sc->m->first_prompt[0] &&
        (memmem(line, len, "\"user/message\"", 14) != NULL ||
         memmem(line, len, "\"message/add\"", 13) != NULL);
    if (!maybe_turn && !maybe_title && !maybe_user) return 0;

    Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL;
    if (data && strcmp(tp, "session/title") == 0) {
        const char *t = json_str(data, "title", "");
        if (*t) bs_sess_utf8_copy_trunc(sc->event_title, sizeof(sc->event_title), t, 200);
    } else if (data && strcmp(tp, "turn/end") == 0) {
        if (strcmp(json_str(json_get(data, "reason"), "kind", ""), "completed") == 0) sc->m->turns++;
    } else if (data && strcmp(tp, "user/message") == 0 && !sc->m->first_prompt[0] &&
               strcmp(json_str(json_get(data, "source"), "kind", ""), "user") == 0) {
        Buf txt; buf_init(&txt); bs_sess_text_of_json(json_get(data, "content"), &txt);
        if (txt.data && txt.len > 0) bs_sess_utf8_copy_trunc(sc->m->first_prompt, sizeof(sc->m->first_prompt), txt.data, 200);
        buf_free(&txt);
    }
    arena_free(&a); return 0;
}

Json *bs_sess_load_titles_obj(Arena *a) {
    BsPaths p; bs_paths_get(&p); Buf raw; buf_init(&raw); Json *obj = NULL;
    if (read_file_buf(p.session_titles, 4 * 1024 * 1024, &raw) == 0 && raw.len > 0) {
        Json *parsed = json_parse(a, raw.data, raw.len, NULL, 0);
        if (parsed && parsed->kind == J_OBJ) obj = parsed;
    }
    buf_free(&raw); return obj;
}

bool bs_sess_build_meta_from_cand(const char *file_path, const char *file_name,
                                  uint64_t mtime_ms, uint64_t size,
                                  const Json *titles_obj, SessionMeta *out) {
    memset(out, 0, sizeof(*out));
    Arena a; arena_init(&a, 4096); Json *hdr = NULL;
    if (session_read_header(file_path, &a, &hdr) < 0) { arena_free(&a); return false; }
    const char *id = json_str(hdr, "id", ""); const Json *ps = json_get(hdr, "parentSession");
    if (!*id || strcmp(json_str(hdr, "origin", ""), "subagent") == 0 || (ps && ps->kind != J_NULL)) {
        arena_free(&a); return false;
    }
    snprintf(out->id, sizeof(out->id), "%s", id); snprintf(out->cwd, sizeof(out->cwd), "%s", json_str(hdr, "cwd", ""));
    snprintf(out->file, sizeof(out->file), "%s", file_path);
    snprintf(out->file_name, sizeof(out->file_name), "%s", file_name);
    out->mtime_ms = mtime_ms; out->size = size; arena_free(&a);

    MetaStreamCtx sc = { .m = out }; (void)session_stream_events(file_path, summarize_event_cb, &sc);
    const char *ct = titles_obj ? json_str(titles_obj, out->id, "") : "";
    if (*ct) bs_sess_utf8_copy_trunc(out->title, sizeof(out->title), ct, 200);
    else if (sc.event_title[0]) snprintf(out->title, sizeof(out->title), "%s", sc.event_title);
    else if (out->first_prompt[0]) bs_sess_utf8_copy_trunc(out->title, sizeof(out->title), out->first_prompt, 40);
    else snprintf(out->title, sizeof(out->title), "(untitled)");
    return true;
}

int session_list(const char *filter_cwd, bool all_projects, size_t limit,
                 SessionMeta **out_items, size_t *out_n) {
    if (!out_items || !out_n) return -1;
    *out_items = NULL; *out_n = 0;

    char root[PATH_MAX], cwdbuf[PATH_MAX]; sessions_root(root, sizeof(root));
    const char *cwd = all_projects ? NULL :
        ((filter_cwd && *filter_cwd) ? filter_cwd : (getcwd(cwdbuf, sizeof(cwdbuf)) ? cwdbuf : "."));

    Arena ta; arena_init(&ta, 4096); Json *titles_obj = bs_sess_load_titles_obj(&ta);
    SessionMeta *res = NULL; size_t count = 0;

    for (int pass = 0; pass < 2; pass++) {
        CandHeap heap = {0};
        if (limit > 0 && pass == 0) {
            heap.bounded = true; heap.cap = limit * 2 + 16;
            if (!(heap.items = calloc(heap.cap, sizeof(*heap.items)))) { arena_free(&ta); return -1; }
        }
        bs_sess_each_project_dir(root, cwd, scan_project_cb, &heap);
        if (heap.len == 0) { free(heap.items); arena_free(&ta); return 0; }
        qsort(heap.items, heap.len, sizeof(*heap.items), cmp_cand_desc);

        size_t out_cap = (limit > 0 && limit < heap.len) ? limit : heap.len;
        count = 0;
        res = calloc(out_cap, sizeof(*res));
        for (size_t i = 0; res && i < heap.len && (limit == 0 || count < limit); i++) {
            SessionMeta meta;
            if (bs_sess_build_meta_from_cand(heap.items[i].file_path, heap.items[i].file_name,
                                             heap.items[i].mtime_ms, heap.items[i].size, titles_obj, &meta))
                res[count++] = meta;
        }
        bool capped = (pass == 0 && limit > 0 && count < limit && heap.bounded && heap.len == heap.cap);
        for (size_t i = 0; i < heap.len; i++) free(heap.items[i].file_path);
        free(heap.items);
        if (!res) { arena_free(&ta); return -1; }
        if (!capped) break;
        free(res); res = NULL;
    }
    arena_free(&ta);
    *out_items = count ? res : (free(res), NULL); *out_n = count;
    return 0;
}

/* ---------- Find ---------- */

typedef struct { const char *id; char *out_dir; size_t cap; bool hit; } FindIdCtx;
static bool find_id_cb(const char *proj_dir, void *vctx) {
    FindIdCtx *fc = (FindIdCtx *)vctx; struct stat st;
    int wn = snprintf(fc->out_dir, fc->cap, "%s/%s", proj_dir, fc->id);
    if (wn > 0 && (size_t)wn < fc->cap && stat(fc->out_dir, &st) == 0 && S_ISDIR(st.st_mode)) {
        fc->hit = true; return false;
    }
    return true;
}

bool bs_sess_find_dir_by_id(const char *id, const char *cwd, char *out_dir, size_t cap) {
    if (!bs_sess_valid_id(id)) return false;
    char root[PATH_MAX]; sessions_root(root, sizeof(root));
    FindIdCtx fc = { id, out_dir, cap, false };
    bs_sess_each_project_dir(root, (cwd && *cwd) ? cwd : NULL, find_id_cb, &fc);
    return fc.hit;
}

typedef struct { const char *needle; bool hit; } SearchCtx;
static int event_search_cb(const char *line, size_t len, void *vctx) {
    SearchCtx *sc = (SearchCtx *)vctx;
    Arena a; arena_init(&a, 2048); Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    const Json *data = (ev && ev->kind == J_OBJ) ? json_get(ev, "data") : NULL, *content = NULL;
    if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(data, "source"), "kind", ""), "user")) {
        content = json_get(data, "content");
    } else if (!strcmp(tp, "assistant/message")) {
        content = json_get(json_get(data, "message"), "content");
    }
    if (content) {
        Buf txt; buf_init(&txt); bs_sess_text_of_json(content, &txt);
        if (txt.data && bs_sess_ascii_strstr_ci(txt.data, sc->needle)) sc->hit = true;
        buf_free(&txt);
    }
    arena_free(&a); return sc->hit ? 1 : 0;
}

static int match_session_in_list(const SessionMeta *all, size_t n, const char *q) {
    if (!all || !n || !q || !*q) return -1;
    size_t qlen = strlen(q); int found_idx = -1, best_tier = 5;
    for (size_t i = 0; i < n; i++) {
        int t = !strcmp(all[i].id, q) ? 0 : !strncmp(all[i].id, q, qlen) ? 1 : !strcasecmp(all[i].title, q) ? 2
              : !strncasecmp(all[i].title, q, qlen) ? 3
              : (bs_sess_ascii_strstr_ci(all[i].title, q) || bs_sess_ascii_strstr_ci(all[i].first_prompt, q)) ? 4 : 5;
        if (t < best_tier) { best_tier = t; found_idx = (int)i; if (t == 0) break; }
    }
    if (found_idx < 0) {
        Buf hay; buf_init(&hay);
        for (size_t i = 0; i < n && found_idx < 0; i++) {
            buf_clear(&hay); buf_printf(&hay, "%s %s", all[i].title, all[i].first_prompt);
            char *wcopy = bs_strdup(q), *sp = NULL; bool all_ok = true;
            for (char *tok = strtok_r(wcopy, " \t\r\n", &sp); tok; tok = strtok_r(NULL, " \t\r\n", &sp)) {
                if (!bs_sess_ascii_strstr_ci(hay.data, tok)) { all_ok = false; break; }
            }
            free(wcopy); if (all_ok) found_idx = (int)i;
        }
        buf_free(&hay);
    }
    for (size_t i = 0; i < n && found_idx < 0; i++) {
        SearchCtx sc = { q, false }; (void)session_stream_events(all[i].file, event_search_cb, &sc);
        if (sc.hit) found_idx = (int)i;
    }
    return found_idx;
}

int session_find(const char *query, const char *cwd, SessionMeta *out) {
    if (!query || !out) return -1;
    char *q = bs_strdup(query); if (!q) return -1;
    trim_ascii(q); if (!*q) { free(q); return -1; }
    if (strcmp(q, "last") == 0) {
        free(q); SessionMeta *items = NULL; size_t n = 0;
        int rc = (session_list(cwd, cwd == NULL, 1, &items, &n) == 0 && n > 0) ? (*out = items[0], 0) : -1;
        free(items); return rc;
    }

    char dir[PATH_MAX];
    if (bs_sess_find_dir_by_id(q, cwd, dir, sizeof(dir)) ||
        (cwd && *cwd && bs_sess_find_dir_by_id(q, NULL, dir, sizeof(dir)))) {
        Buf lpath; buf_init(&lpath); char fname[64]; struct stat st; bool ok = false;
        if (bs_sess_find_best_log(dir, &lpath, fname, sizeof(fname)) && stat(lpath.data, &st) == 0) {
            Arena ta; arena_init(&ta, 4096);
            ok = bs_sess_build_meta_from_cand(lpath.data, fname, bs_sess_stat_mtime_ms(&st),
                                              (uint64_t)st.st_size, bs_sess_load_titles_obj(&ta), out);
            arena_free(&ta);
        }
        buf_free(&lpath);
        if (ok) { free(q); return 0; }
    }

    SessionMeta *all = NULL; size_t n = 0;
    int found_idx = -1;
    if (session_list(cwd, cwd == NULL, 0, &all, &n) == 0 && n > 0)
        found_idx = match_session_in_list(all, n, q);
    if (found_idx < 0 && cwd && *cwd) {
        free(all); all = NULL; n = 0;
        if (session_list(NULL, true, 0, &all, &n) == 0 && n > 0)
            found_idx = match_session_in_list(all, n, q);
    }
    if (found_idx >= 0) *out = all[found_idx];
    free(all); free(q);
    return found_idx >= 0 ? 0 : -1;
}
