#include "sessions_int.h"

/* ---------- Rename & Delete ---------- */

int session_rename(const char *id, const char *title) {
    if (!id || !*id) return -1;
    BsPaths p; bs_paths_get(&p); Arena a; arena_init(&a, 4096);
    Json *obj = bs_sess_load_titles_obj(&a); if (!obj) obj = json_new_obj(&a);
    if (!title || !*title) {
        if (!json_get(obj, id)) { arena_free(&a); return 0; }
        json_obj_del(obj, id);
    } else {
        json_obj_set(&a, obj, id, json_new_str(&a, title));
    }
    Buf out; buf_init(&out); json_write(&out, obj); buf_push_c(&out, '\n');
    int rc = write_atomic(p.session_titles, out.data, out.len, 0600);
    buf_free(&out); arena_free(&a); return rc;
}

static uint64_t walk_path_tree(const char *path, bool remove_tree) {
    struct stat st;
    if (lstat(path, &st) != 0 || (!remove_tree && S_ISLNK(st.st_mode))) return 0;
    if (!S_ISDIR(st.st_mode)) { if (remove_tree) (void)unlink(path); return (uint64_t)st.st_size; }
    DIR *dp = opendir(path); uint64_t sum = 0;
    if (dp) {
        Buf sub; buf_init(&sub);
        for (struct dirent *de; (de = readdir(dp)) != NULL; ) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            buf_clear(&sub); buf_printf(&sub, "%s/%s", path, de->d_name);
            sum += walk_path_tree(sub.data, remove_tree);
        }
        buf_free(&sub); closedir(dp);
    }
    if (remove_tree) (void)rmdir(path);
    return sum;
}

int session_delete(const char *id, const char *cwd) {
    if (!bs_sess_valid_id(id)) return -1;
    char dir[PATH_MAX], root[PATH_MAX], nroot[PATH_MAX], ndir[PATH_MAX];
    if (!bs_sess_find_dir_by_id(id, cwd, dir, sizeof(dir)) &&
        !(cwd && bs_sess_find_dir_by_id(id, NULL, dir, sizeof(dir)))) return -1;
    sessions_root(root, sizeof(root));
    bs_sess_norm_path(root, nroot, sizeof(nroot));
    bs_sess_norm_path(dir, ndir, sizeof(ndir));
    size_t rlen = strlen(nroot);
    if (strncmp(ndir, nroot, rlen) != 0 || ndir[rlen] != '/') return -1;

    Buf trash; buf_init(&trash);
    buf_printf(&trash, "%s/.deleting-%d-%llu-%s", root, (int)getpid(), (unsigned long long)now_ms(), id);
    int rc = rename(dir, trash.data);
    if (rc != 0 && errno != ENOENT) { buf_free(&trash); return -1; }
    if (rc == 0) (void)walk_path_tree(trash.data, true);
    buf_free(&trash);

    char *slash = strrchr(dir, '/');
    if (slash && slash > dir) { *slash = '\0'; (void)rmdir(dir); }
    (void)session_rename(id, ""); return 0;
}

/* ---------- Export, Usage & Disk Usage ---------- */

static int resolve_session_ref(const char *id, const char *cwd, SessionMeta *out) {
    if (!id || !*id || strcmp(id, "last") == 0) return session_find("last", cwd, out);
    return (session_find(id, cwd, out) == 0 || (cwd && session_find(id, NULL, out) == 0)) ? 0 : -1;
}

typedef struct { Arena *a; Json *header; Json *events; } ExportCollect;

static int collect_events_cb(const char *line, size_t len, void *vctx) {
    ExportCollect *ec = (ExportCollect *)vctx; Json *val = json_parse(ec->a, line, len, NULL, 0);
    if (!val || val->kind != J_OBJ) return 0;
    if (!ec->header && ec->events->u.arr.len == 0 && !strcmp(json_str(val, "type", ""), "session")) ec->header = val;
    else json_arr_push(ec->a, ec->events, val);
    return 0;
}

static void format_started_stamp(const Json *hdr, char *out, size_t cap) {
    out[0] = '\0'; const Json *cv = json_get(hdr, "createdAt");
    if (cv && cv->kind == J_NUM) {
        time_t sec = (time_t)(cv->u.num / 1000.0); struct tm ltm;
        if (localtime_r(&sec, &ltm)) strftime(out, cap, "%Y-%m-%d %H:%M:%S %Z", &ltm);
    } else if (cv && cv->kind == J_STR && cv->u.str.s) { snprintf(out, cap, "%s", cv->u.str.s); }
}

static void append_fenced_trunc(Buf *out, const Buf *body) {
    if (body->data && body->len > 0) buf_push(out, body->data, body->len > 4000 ? 4000 : body->len);
    buf_puts(out, "\n```\n\n");
}

int session_export(const char *id, const char *cwd, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;

    Arena a; arena_init(&a, 16384); ExportCollect ec = { &a, NULL, json_new_arr(&a) };
    if (session_stream_events(meta.file, collect_events_cb, &ec) < 0) { arena_free(&a); return -1; }
    if (!ec.header) ec.header = json_new_obj(&a);
    if (as_json) {
        Json *root = json_new_obj(&a);
        json_obj_set(&a, root, "header", ec.header); json_obj_set(&a, root, "events", ec.events);
        json_write(out, root); buf_push_c(out, '\n'); arena_free(&a); return 0;
    }
    size_t n_ev = ec.events->u.arr.len;
    char started[64]; format_started_stamp(ec.header, started, sizeof(started));
    buf_printf(out, "# %s\n\n- session: %s\n- cwd: %s\n- started: %s\n\n", meta.title, meta.id, meta.cwd, started);
    const Json *last_queue = NULL;
    Buf tmp; buf_init(&tmp);
    for (size_t i = 0; i < n_ev; i++) {
        const Json *ev = ec.events->u.arr.items[i], *d = json_get(ev, "data");
        const char *tp = json_str(ev, "type", "");
        if (!d) continue;
        if (!strcmp(tp, "user/message") && !strcmp(json_str(json_get(d, "source"), "kind", ""), "user") &&
            json_get(d, "content")) {
            buf_clear(&tmp); bs_sess_text_of_json(json_get(d, "content"), &tmp);
            buf_printf(out, "## User\n\n%s\n\n", tmp.data && *tmp.data ? tmp.data : "[attached media]");
        } else if (!strcmp(tp, "assistant/message")) {
            const Json *msg = json_get(d, "message"), *c = json_get(msg, "content");
            if (!c) continue;
            buf_clear(&tmp); bs_sess_text_of_json(c, &tmp); if (tmp.data) trim_ascii(tmp.data);
            if (tmp.data && *tmp.data) {
                const char *mdl = json_str(json_get(msg, "source"), "model", "");
                if (*mdl) buf_printf(out, "## Assistant (%s)\n\n%s\n\n", mdl, tmp.data);
                else buf_printf(out, "## Assistant\n\n%s\n\n", tmp.data);
            }
            for (size_t j = 0; c->kind == J_ARR && j < c->u.arr.len; j++) {
                const Json *it = c->u.arr.items[j]; const char *ct = json_str(it, "type", "");
                if (strcmp(ct, "toolCall") != 0 && strcmp(ct, "tool_call") != 0) continue;
                const char *tname = json_str(it, "name", "");
                if (!*tname) tname = json_str(it, "toolName", "tool");
                const Json *args = json_get(it, "arguments"); if (!args) args = json_get(it, "input");
                buf_clear(&tmp); if (args) json_write(&tmp, args); else buf_puts(&tmp, "{}");
                buf_printf(out, "### Tool call: %s\n\n```json\n", tname); append_fenced_trunc(out, &tmp);
            }
        } else if (!strcmp(tp, "tool/result") && json_get(d, "message")) {
            const Json *msg = json_get(d, "message"); buf_clear(&tmp); bs_sess_text_of_json(json_get(msg, "content"), &tmp);
            buf_printf(out, "### Tool result%s\n\n```\n", json_bool(msg, "isError", false) ? " (error)" : "");
            append_fenced_trunc(out, &tmp);
        } else if (!strcmp(tp, "turn/end")) {
            const Json *rsn = json_get(d, "reason");
            const char *kind = json_str(rsn, "kind", "completed");
            if (strcmp(kind, "completed") != 0) {
                const char *emsg = json_str(rsn, "message", json_str(rsn, "code", "Turn ended with an error"));
                int64_t tn = json_i64(d, "turn", 0);
                buf_printf(out, "> **Error (turn %lld):** %s\n\n", (long long)tn, emsg);
            }
        } else if (!strcmp(tp, "turn/error")) {
            const char *emsg = json_str(d, "message", json_str(d, "error", "Turn ended with an error"));
            buf_printf(out, "> **Error:** %s\n\n", emsg);
        } else if (!strcmp(tp, "session/queue")) {
            last_queue = json_get(d, "items");
        }
    }
    if (last_queue && last_queue->kind == J_ARR && last_queue->u.arr.len > 0) {
        buf_puts(out, "## Queued\n\n");
        for (size_t i = 0; i < last_queue->u.arr.len; i++) {
            const Json *it = last_queue->u.arr.items[i];
            if (it && it->kind == J_STR && it->u.str.s && it->u.str.s[0])
                buf_printf(out, "- %s\n", it->u.str.s);
        }
        buf_push_c(out, '\n');
    }
    buf_free(&tmp); arena_free(&a); return 0;
}

typedef struct { size_t turn; uint64_t input, output, total; char **models; size_t n_models; } TurnUsage;
typedef struct { TurnUsage *rows; size_t n_rows, cap_rows; } UsageAccum;

static const Json *last_stream_usage_json(const Json *stream) {
    for (size_t i = (stream && stream->kind == J_ARR) ? stream->u.arr.len : 0; i > 0; i--) {
        const Json *chunk = json_get(stream->u.arr.items[i - 1], "chunk");
        if (!strcmp(json_str(chunk, "type", ""), "usage")) return json_get(chunk, "usage");
    }
    return NULL;
}

static int usage_event_cb(const char *line, size_t len, void *vctx) {
    UsageAccum *ua = (UsageAccum *)vctx;
    Arena a; arena_init(&a, 4096); int rc = 0;
    Json *ev = json_parse(&a, line, len, NULL, 0);
    const char *tp = (ev && ev->kind == J_OBJ) ? json_str(ev, "type", "") : "";
    if (strcmp(tp, "assistant/message") != 0 && strcmp(tp, "assistant/attempt") != 0) goto done;

    const Json *d = json_get(ev, "data"), *u = json_get(d, "usage");
    if (!u && d) u = last_stream_usage_json(json_get(d, "stream"));
    if (!u) goto done;

    size_t tnum = (size_t)json_i64(d, "turn", 0);
    uint64_t inp = (uint64_t)json_i64(u, "inputTokens", 0), outp = (uint64_t)json_i64(u, "outputTokens", 0);
    int64_t tot_raw = json_i64(u, "totalTokens", -1);
    uint64_t tot = tot_raw >= 0 ? (uint64_t)tot_raw : (inp + outp);

    TurnUsage *row = NULL;
    for (size_t i = 0; i < ua->n_rows && !row; i++) { if (ua->rows[i].turn == tnum) row = &ua->rows[i]; }
    if (!row) {
        if (ua->n_rows == ua->cap_rows) {
            size_t nc = ua->cap_rows ? ua->cap_rows * 2 : 16;
            TurnUsage *nr = realloc(ua->rows, nc * sizeof(*nr));
            if (!nr) { rc = -1; goto done; }
            ua->rows = nr; ua->cap_rows = nc;
        }
        row = &ua->rows[ua->n_rows++]; memset(row, 0, sizeof(*row)); row->turn = tnum;
    }
    row->input += inp; row->output += outp; row->total += tot;

    const char *mdl = json_str(json_get(json_get(d, "message"), "source"), "model", "");
    if (*mdl) {
        bool seen = false;
        for (size_t k = 0; k < row->n_models && !seen; k++) seen = (strcmp(row->models[k], mdl) == 0);
        if (!seen) {
            char **nm = realloc(row->models, (row->n_models + 1) * sizeof(*nm));
            if (nm) { row->models = nm; row->models[row->n_models++] = bs_strdup(mdl); }
        }
    }
done:
    arena_free(&a); return rc;
}

static int cmp_turn_usage(const void *pa, const void *pb) {
    const TurnUsage *a = (const TurnUsage *)pa, *b = (const TurnUsage *)pb;
    return (a->turn > b->turn) - (a->turn < b->turn);
}

int session_usage_report(const char *id, const char *cwd, long turn_filter, bool as_json, Buf *out) {
    if (!out) return -1;
    SessionMeta meta; if (resolve_session_ref(id, cwd, &meta) < 0) return -1;
    UsageAccum ua = {0}; int rc = session_stream_events(meta.file, usage_event_cb, &ua);
    if (rc == 0 && ua.n_rows > 1) qsort(ua.rows, ua.n_rows, sizeof(*ua.rows), cmp_turn_usage);
    uint64_t sum_in = 0, sum_out = 0, sum_tot = 0; size_t matched = 0;
    for (size_t i = 0; i < ua.n_rows; i++) {
        if (turn_filter >= 0 && (long)ua.rows[i].turn != turn_filter) continue;
        matched++; sum_in += ua.rows[i].input; sum_out += ua.rows[i].output; sum_tot += ua.rows[i].total;
    }
    if (rc == 0 && turn_filter >= 0 && matched == 0) rc = -1;
    if (rc != 0) goto cleanup;
    if (as_json) {
        buf_push_c(out, '{'); bs_sess_json_str_kv(out, "session_id", meta.id, false);
        bs_sess_json_str_kv(out, "title", meta.title, true); buf_puts(out, ",\"turns\":[");
        bool first = true;
        for (size_t i = 0; i < ua.n_rows; i++) {
            const TurnUsage *r = &ua.rows[i];
            if (turn_filter >= 0 && (long)r->turn != turn_filter) continue;
            if (!first) buf_push_c(out, ',');
            first = false;
            buf_printf(out, "{\"turn\":%zu,\"input\":%llu,\"output\":%llu,\"total\":%llu,\"models\":[",
                       r->turn, (unsigned long long)r->input,
                       (unsigned long long)r->output, (unsigned long long)r->total);
            for (size_t k = 0; k < r->n_models; k++) {
                if (k > 0) buf_push_c(out, ',');
                buf_push_c(out, '"'); json_escape_append(out, r->models[k], strlen(r->models[k])); buf_push_c(out, '"');
            }
            buf_puts(out, "]}");
        }
        buf_printf(out, "],\"input\":%llu,\"output\":%llu,\"total\":%llu}\n",
                   (unsigned long long)sum_in, (unsigned long long)sum_out, (unsigned long long)sum_tot);
    } else {
        buf_printf(out, "session: %s (%s)\n", meta.id, meta.title);
        for (size_t i = 0; i < ua.n_rows; i++) {
            const TurnUsage *r = &ua.rows[i];
            if (turn_filter < 0 || (long)r->turn == turn_filter)
                buf_printf(out, "  turn %zu: in=%llu out=%llu total=%llu\n", r->turn,
                           (unsigned long long)r->input, (unsigned long long)r->output, (unsigned long long)r->total);
        }
        buf_printf(out, "total: in=%llu out=%llu total=%llu\n",
                   (unsigned long long)sum_in, (unsigned long long)sum_out, (unsigned long long)sum_tot);
    }
cleanup:
    for (size_t i = 0; i < ua.n_rows; i++) str_list_free(ua.rows[i].models, ua.rows[i].n_models);
    free(ua.rows); return rc;
}

void bs_disk_usage_report(bool as_json, Buf *out) {
    if (!out) return;
    BsPaths p; bs_paths_get(&p); char sroot[PATH_MAX], hdir[PATH_MAX + 16];
    sessions_root(sroot, sizeof(sroot)); bs_sess_resolve_harness_dir(&p, true, hdir, sizeof(hdir));

    const char *areas[7] = { "sessions", "session cache", "worktrees", "logs", "cache", "skills", "total" };
    const char *bases[7] = { sroot, hdir, p.bs_home, p.logs_dir, p.bs_home, p.bs_home, p.bs_home };
    const char *subs[7]  = { NULL, "/storages", "/worktrees", NULL, "/cache", "/skills", NULL };

    if (as_json) buf_push_c(out, '[');
    for (size_t i = 0; i < 7; i++) {
        char pbuf[PATH_MAX + 32];
        const char *path = subs[i] ? (snprintf(pbuf, sizeof(pbuf), "%s%s", bases[i], subs[i]), pbuf) : bases[i];
        uint64_t bytes = walk_path_tree(path, false);
        if (as_json) {
            if (i > 0) buf_push_c(out, ',');
            buf_push_c(out, '{'); bs_sess_json_str_kv(out, "area", areas[i], false); bs_sess_json_str_kv(out, "path", path, true);
            buf_printf(out, ",\"bytes\":%llu}", (unsigned long long)bytes);
        } else {
            buf_printf(out, "%-14s %12llu  %s\n", areas[i], (unsigned long long)bytes, path);
        }
    }
    if (as_json) buf_puts(out, "]\n");
}
