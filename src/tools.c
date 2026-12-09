#include "bs.h"
#include <regex.h>

#define READ_DEF_LIMIT 200
#define READ_MAX_BYTES (128U * 1024U)
#define GLOB_MAX_HITS 500
#define GREP_MAX_FILE 2000000LL
#define GREP_MAX_HITS 200
#define WEB_FETCH_MAX (64U * 1024U)
#define PTC_DEF_TIMEOUT_MS 30000
#define PTC_MAX_CALLS 256

typedef struct { const char *name, *desc, *params; } SchemaDef;

static const SchemaDef CORE_SCHEMAS[] = {
    {"read", "Read file with optional 1-based offset and limit.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"offset\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}}}"},
    {"write", "Create or overwrite a file.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"}},\"required\":[\"content\"]}"},
    {"edit", "Replace exact text inside a file.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"file_path\":{\"type\":\"string\"},\"old_string\":{\"type\":\"string\"},\"new_string\":{\"type\":\"string\"},\"replace_all\":{\"type\":\"boolean\"}},\"required\":[\"old_string\",\"new_string\"]}"},
    {"apply_patch", "Apply a structured patch (*** Begin Patch ... *** End Patch).", "{\"type\":\"object\",\"properties\":{\"patch\":{\"type\":\"string\"}},\"required\":[\"patch\"]}"},
    {"glob", "Find files matching a glob pattern.", "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}},\"required\":[\"pattern\"]}"},
    {"grep", "Search file contents with regex.", "{\"type\":\"object\",\"properties\":{\"pattern\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"glob\":{\"type\":\"string\"},\"case_insensitive\":{\"type\":\"boolean\"},\"limit\":{\"type\":\"integer\"}},\"required\":[\"pattern\"]}"},
    {"list_dir", "List files and directories at a path.", "{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"}}}"},
    {"bash", "Execute a shell command in the workspace.", "{\"type\":\"object\",\"properties\":{\"command\":{\"type\":\"string\"},\"timeout_ms\":{\"type\":\"integer\"},\"working_directory\":{\"type\":\"string\"}},\"required\":[\"command\"]}"},
    {"todo_write", "Replace the session task checklist.", "{\"type\":\"object\",\"properties\":{\"todos\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"id\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},\"status\":{\"type\":\"string\"},\"priority\":{\"type\":\"string\"}},\"required\":[\"id\",\"content\",\"status\"]}}},\"required\":[\"todos\"]}"},
    {"skill", "Load a skill's SKILL.md by name, or list skills.", "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}}}"},
};

static void jstr_n(Buf *b, const char *s, size_t n) { buf_push_c(b, '"'); json_escape_append(b, s, n); buf_push_c(b, '"'); }

static void emit_schema(Buf *out, bool *first, const char *name, const char *desc, const char *params) {
    if (!*first) buf_push_c(out, ',');
    *first = false;
    buf_puts(out, "{\"type\":\"function\",\"function\":{\"name\":"); jstr_n(out, name, strlen(name));
    buf_puts(out, ",\"description\":"); jstr_n(out, desc, strlen(desc));
    buf_printf(out, ",\"parameters\":%s}}", params);
}

void builtin_tool_schemas(const ToolContext *ctx, bool include_ptc, bool include_subagent, Buf *out_json_array) {
    if (!out_json_array) return;
    buf_clear(out_json_array); buf_push_c(out_json_array, '[');
    bool first = true;
    for (size_t i = 0; i < sizeof(CORE_SCHEMAS) / sizeof(CORE_SCHEMAS[0]); i++)
        emit_schema(out_json_array, &first, CORE_SCHEMAS[i].name, CORE_SCHEMAS[i].desc, CORE_SCHEMAS[i].params);
    if (ctx && ctx->web_enabled) {
        emit_schema(out_json_array, &first, "web_search", "Search web via OpenRouter.", "{\"type\":\"object\",\"properties\":{\"query\":{\"type\":\"string\"}},\"required\":[\"query\"]}");
        emit_schema(out_json_array, &first, "web_fetch", "Fetch text content from a URL.", "{\"type\":\"object\",\"properties\":{\"url\":{\"type\":\"string\"}},\"required\":[\"url\"]}");
    }
    if (include_ptc)
        emit_schema(out_json_array, &first, "run_code", "Execute async Python 3 with await tools.<name>(args).", "{\"type\":\"object\",\"properties\":{\"code\":{\"type\":\"string\"}},\"required\":[\"code\"]}");
    if (include_subagent)
        emit_schema(out_json_array, &first, "subagent", "Delegate a self-contained task to a subagent.", "{\"type\":\"object\",\"properties\":{\"task\":{\"type\":\"string\"},\"prompt\":{\"type\":\"string\"}},\"required\":[\"task\"]}");
    buf_push_c(out_json_array, ']');
}

static bool path_join2(char *out, size_t cap, const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la + 1 + lb >= cap) { if (cap) out[0] = '\0'; return false; }
    memcpy(out, a, la); out[la] = '/'; memcpy(out + la + 1, b, lb + 1); return true;
}

static int resolve_and_check(const ToolContext *ctx, const char *raw, char *abs_out, size_t cap, Buf *out) {
    const char *base = ctx->cwd[0] ? ctx->cwd : ".";
    if (!raw || !raw[0]) normalize_lexical_path(base, abs_out, cap);
    else if (raw[0] == '/') normalize_lexical_path(raw, abs_out, cap);
    else { char j[PATH_MAX * 2]; snprintf(j, sizeof(j), "%s/%s", base, raw); normalize_lexical_path(j, abs_out, cap); }
    if (hidden_paths_match(&ctx->hidden, abs_out)) { if (out) buf_printf(out, "access denied: %s is protected", abs_out); return -1; }
    return 0;
}

static const char *rel_or_abs(const ToolContext *ctx, const char *abs_p) {
    size_t clen = strlen(ctx->cwd);
    return (clen > 0 && !strncmp(abs_p, ctx->cwd, clen) && abs_p[clen] == '/') ? abs_p + clen + 1 : abs_p;
}

static int check_deny(const ToolContext *ctx, const char *tool, const char *arg, Buf *out) {
    if (ctx->cfg && match_rule_list(ctx->cfg->deny_rules, ctx->cfg->n_deny_rules, tool, arg, ctx->cwd)) {
        buf_printf(out, "blocked by deny rule for %s", tool); return -1;
    }
    return 0;
}

static int authorize_tool(ToolContext *ctx, const char *tool, const char *arg, const char *summary,
                          const char *detail, bool is_net, bool is_edit, bool is_esc, bool force_approval,
                          Buf *out, bool *out_declined) {
    if (check_deny(ctx, tool, arg, out) != 0) return -1;
    if (is_edit && (ctx->mode == MODE_PLAN || ctx->sandbox == SANDBOX_READ_ONLY)) {
        buf_puts(out, "rejected: read-only/plan mode forbids edits"); return -1;
    }
    if (!strcmp(tool, "bash") && ctx->mode == MODE_PLAN) {
        buf_puts(out, "rejected: plan mode forbids bash"); return -1;
    }
    if (!force_approval &&
        ((ctx->cfg && match_allow_rule_list(ctx->cfg->allow_rules, ctx->cfg->n_allow_rules, tool, arg, ctx->cwd)) ||
         match_allow_rule_list(ctx->session_allows, ctx->n_session_allows, tool, arg, ctx->cwd))) return 0;
    if (ctx->mode == MODE_PLAN || ctx->mode == MODE_DONT_ASK) {
        buf_printf(out, "declined by %s mode", mode_id_name(ctx->mode)); if (out_declined) *out_declined = true; return -1;
    }
    if (!((ctx->mode == MODE_ASK) || (ctx->mode == MODE_AUTO && (is_net || is_esc)))) return 0;
    if (!ctx->approve_cb) { buf_puts(out, "approval required in non-interactive mode"); if (out_declined) *out_declined = true; return -1; }
    ApprovalRequest req = {tool, summary ? summary : tool, detail ? detail : "", is_net, is_esc};
    ApprovalDecision d = ctx->approve_cb(&req, ctx->approve_ctx);
    if (d == APPROVE_ONCE) return 0;
    if (d == APPROVE_ALWAYS) {
        char rbuf[256]; const char *rule = tool;
        if (!strcmp(tool, "bash") && arg) {
            while (isspace((unsigned char)*arg)) arg++;
            size_t n = 0; while (arg[n] && !isspace((unsigned char)arg[n]) && n < 120) n++;
            snprintf(rbuf, sizeof(rbuf), n ? "Bash(%.*s:*)" : "Bash", (int)n, arg); rule = rbuf;
        }
        ctx->session_allows = (char **)realloc(ctx->session_allows, (ctx->n_session_allows + 1) * sizeof(char *));
        if (!ctx->session_allows) abort();
        ctx->session_allows[ctx->n_session_allows++] = bs_strdup(rule); return 0;
    }
    if (out_declined) *out_declined = true;
    buf_puts(out, "declined by user"); return -1;
}

static int parent_dir_ensure(const char *abs_path) {
    char p[PATH_MAX]; snprintf(p, sizeof(p), "%s", abs_path); char *sl = strrchr(p, '/');
    if (!sl || sl == p) return 0;
    *sl = '\0'; return ensure_dir_p(p, 0755);
}

static size_t count_lines(const char *s) {
    if (!s || !s[0]) return 0;
    size_t n = 0; for (const char *p = s; *p; p++) if (*p == '\n') n++;
    return n + (s[strlen(s) - 1] != '\n' ? 1 : 0);
}

/* ---------- File Tools: read, write, edit, apply_patch ---------- */

static int tool_read(ToolContext *ctx, const Json *args, Buf *out) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL));
    if (!raw || !raw[0]) { buf_puts(out, "read requires path"); return -1; }
    char abs[PATH_MAX];
    if (check_deny(ctx, "read", raw, out) != 0 || resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    int64_t off = json_i64(args, "offset", 1), lim = json_i64(args, "limit", READ_DEF_LIMIT);
    if (off < 1) off = 1;
    if (lim < 1) lim = READ_DEF_LIMIT;
    FILE *fp = fopen(abs, "rb"); if (!fp) { buf_printf(out, "read %s: %s", abs, strerror(errno)); return -1; }
    char chunk[4096]; size_t lineno = 1, emitted = 0; bool at_sol = true, more = false;
    while (fgets(chunk, sizeof(chunk), fp)) {
        size_t clen = strlen(chunk); bool has_nl = (clen > 0 && chunk[clen - 1] == '\n');
        if (lineno >= (size_t)off) {
            if (emitted >= (size_t)lim || out->len >= READ_MAX_BYTES) { more = true; break; }
            if (at_sol) buf_printf(out, "%5zu | ", lineno);
            size_t room = (out->len < READ_MAX_BYTES) ? (READ_MAX_BYTES - out->len) : 0, take = clen < room ? clen : room;
            buf_push(out, chunk, take);
            if (take < clen) { more = true; break; }
            if (has_nl) emitted++;
        }
        if (has_nl) { lineno++; at_sol = true; } else at_sol = false;
    }
    fclose(fp);
    if (!at_sol && lineno >= (size_t)off && emitted < (size_t)lim && out->len < READ_MAX_BYTES) buf_push_c(out, '\n');
    if (more) buf_puts(out, "... (truncated)\n");
    return 0;
}

static int tool_write(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL)), *content = json_str(args, "content", NULL);
    if (!raw || !raw[0] || !content) { buf_puts(out, "write requires path and content"); return -1; }
    char abs[PATH_MAX];
    if (resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    if (authorize_tool(ctx, "write", raw, raw, "writes file", false, true, false, false, out, out_declined) != 0) return -1;
    struct stat st; bool existed = (stat(abs, &st) == 0);
    if (parent_dir_ensure(abs) != 0 || write_atomic(abs, content, strlen(content), 0644) != 0) {
        buf_printf(out, "write %s: %s", abs, strerror(errno)); return -1;
    }
    buf_printf(out, "%s %s (%zu lines)", existed ? "Wrote" : "Created", rel_or_abs(ctx, abs), count_lines(content));
    return 0;
}

static void emit_diff_lines(Buf *out, char sign, const char *s, size_t max_lines) {
    size_t n = 0;
    for (const char *p = s; *p && n < max_lines; ) {
        const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
        buf_printf(out, "%c %.*s\n", sign, (int)len, p); n++; if (!nl) break; p = nl + 1;
    }
}

static int tool_edit(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL));
    const char *old_s = json_str(args, "old_string", json_str(args, "old_str", NULL));
    const char *new_s = json_str(args, "new_string", json_str(args, "new_str", NULL));
    bool rep_all = json_bool(args, "replace_all", false); char abs[PATH_MAX];
    if (!raw || !raw[0] || !old_s || !new_s) { buf_puts(out, "edit requires path, old_string, new_string"); return -1; }
    if (resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    Buf before, after, preview; buf_init(&before); buf_init(&after); buf_init(&preview);
    if (read_file_buf(abs, 8U * 1024U * 1024U, &before) != 0) { buf_free(&before); buf_printf(out, "edit %s: %s", abs, strerror(errno)); return -1; }
    const char *src = before.data ? before.data : "", *hit = old_s[0] ? strstr(src, old_s) : NULL;
    if (!hit) { buf_free(&before); buf_printf(out, "old_string not found in %s", abs); return -1; }
    buf_printf(&preview, "- %s\n+ %s", old_s, new_s);
    int auth = authorize_tool(ctx, "edit", raw, raw, preview.data, false, true, false, false, out, out_declined);
    buf_free(&preview); if (auth != 0) { buf_free(&before); return -1; }
    size_t ol = strlen(old_s), nl = strlen(new_s), reps = 0; const char *cur = src;
    while (hit) { buf_push(&after, cur, (size_t)(hit - cur)); buf_push(&after, new_s, nl); cur = hit + ol; reps++; hit = rep_all ? strstr(cur, old_s) : NULL; }
    buf_puts(&after, cur); int wrc = write_atomic(abs, after.data ? after.data : "", after.len, 0644);
    buf_free(&before); buf_free(&after);
    if (wrc != 0) { buf_printf(out, "write %s: %s", abs, strerror(errno)); return -1; }
    size_t dn = count_lines(old_s) * reps, an = count_lines(new_s) * reps;
    buf_printf(out, "Updated %s (+%zu/-%zu)\n@@ -%zu +%zu @@\n", rel_or_abs(ctx, abs), an, dn, dn, an);
    emit_diff_lines(out, '-', old_s, 20); emit_diff_lines(out, '+', new_s, 20); return 0;
}

static const char *next_line(const char *p, char *buf, size_t cap) {
    if (!p || !*p) return NULL;
    const char *nl = strchr(p, '\n'); size_t len = nl ? (size_t)(nl - p) : strlen(p);
    while (len > 0 && p[len - 1] == '\r') len--;
    if (len >= cap) len = cap - 1;
    memcpy(buf, p, len); buf[len] = '\0'; return nl ? nl + 1 : p + strlen(p);
}

static int patch_update_file(const char *abs, const char **cursor, Buf *out) {
    Buf text; buf_init(&text);
    if (read_file_buf(abs, 8U * 1024U * 1024U, &text) != 0) { buf_free(&text); buf_printf(out, "read %s: %s", abs, strerror(errno)); return -1; }
    char line[8192];
    while (**cursor && strncmp(*cursor, "*** ", 4) != 0) {
        const char *nxt = next_line(*cursor, line, sizeof(line)); if (!nxt) break;
        *cursor = nxt; if (strncmp(line, "@@", 2) != 0) continue;
        Buf ob, nb; buf_init(&ob); buf_init(&nb);
        while (**cursor && strncmp(*cursor, "@@", 2) && strncmp(*cursor, "*** ", 4)) {
            nxt = next_line(*cursor, line, sizeof(line)); if (!nxt) break;
            *cursor = nxt;
            if (line[0] == ' ') { if (ob.len) buf_push_c(&ob, '\n'); if (nb.len) buf_push_c(&nb, '\n'); buf_puts(&ob, line + 1); buf_puts(&nb, line + 1); }
            else if (line[0] == '-') { if (ob.len) buf_push_c(&ob, '\n'); buf_puts(&ob, line + 1); }
            else if (line[0] == '+') { if (nb.len) buf_push_c(&nb, '\n'); buf_puts(&nb, line + 1); }
        }
        const char *os = ob.data ? ob.data : "", *ns = nb.data ? nb.data : "", *pos = (os[0] && text.data) ? strstr(text.data, os) : NULL;
        if (os[0] && !pos) { buf_free(&ob); buf_free(&nb); buf_free(&text); buf_printf(out, "patch hunk not found in %s", abs); return -1; }
        if (pos) { Buf nx; buf_init(&nx); buf_push(&nx, text.data, (size_t)(pos - text.data)); buf_puts(&nx, ns); buf_puts(&nx, pos + ob.len); buf_free(&text); text = nx; }
        else if (ns[0]) buf_puts(&text, ns);
        buf_free(&ob); buf_free(&nb);
    }
    int rc = write_atomic(abs, text.data ? text.data : "", text.len, 0644); buf_free(&text);
    if (rc != 0) buf_printf(out, "write %s: %s", abs, strerror(errno));
    return rc == 0 ? 0 : -1;
}

static int tool_apply_patch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *p = json_str(args, "patch", NULL); if (!p) { buf_puts(out, "apply_patch requires patch"); return -1; }
    Buf summary; buf_init(&summary); char line[8192], abs[PATH_MAX]; int rc = 0;
    while (rc == 0 && (p = next_line(p, line, sizeof(line))) != NULL) {
        int kind = !strncmp(line, "*** Add File: ", 14) ? 1 : !strncmp(line, "*** Delete File: ", 17) ? 2 : !strncmp(line, "*** Update File: ", 17) ? 3 : 0;
        if (!kind) continue;
        const char *raw = line + (kind == 1 ? 14 : 17);
        if (resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0 ||
            authorize_tool(ctx, "apply_patch", raw, raw, kind == 1 ? "creates file" : kind == 2 ? "deletes file" : "patches file", false, true, false, false, out, out_declined) != 0) { rc = -1; break; }
        if (kind == 1) {
            Buf c; buf_init(&c);
            while (*p && strncmp(p, "*** ", 4) != 0) { char l2[8192]; p = next_line(p, l2, sizeof(l2)); if (l2[0] == '+') { buf_puts(&c, l2 + 1); buf_push_c(&c, '\n'); } }
            if (parent_dir_ensure(abs) != 0 || write_atomic(abs, c.data ? c.data : "", c.len, 0644) != 0) { buf_printf(out, "add %s failed", raw); rc = -1; } else buf_printf(&summary, "Created %s\n", raw);
            buf_free(&c);
        } else if (kind == 2) {
            if (unlink(abs) != 0) { buf_printf(out, "delete %s: %s", raw, strerror(errno)); rc = -1; } else buf_printf(&summary, "Deleted %s\n", raw);
        } else {
            if (patch_update_file(abs, &p, out) != 0) rc = -1; else buf_printf(&summary, "Updated %s\n", raw);
        }
    }
    if (rc == 0) { if (summary.len) buf_push(out, summary.data, summary.len); else buf_puts(out, "patch applied"); }
    buf_free(&summary); return rc;
}

/* ---------- Tree Walker: glob, grep, list_dir ---------- */

typedef int (*walk_file_cb)(const char *abs_p, const char *rel_p, const char *base_name, void *ud);

static void walk_dir_rec(const ToolContext *ctx, const char *dir, const char *rel_prefix, walk_file_cb cb, void *ud, int depth) {
    if (depth >= 64) return;
    DIR *dp = opendir(dir); if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *nm = ent->d_name; char full[PATH_MAX], rel[PATH_MAX];
        if (!strcmp(nm, ".") || !strcmp(nm, "..") || !path_join2(full, sizeof(full), dir, nm) || hidden_paths_match(&ctx->hidden, full)) continue;
        if (rel_prefix[0]) { if (!path_join2(rel, sizeof(rel), rel_prefix, nm)) continue; } else snprintf(rel, sizeof(rel), "%s", nm);
        struct stat st; if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(nm, ".git") && strcmp(nm, "node_modules") && strcmp(nm, "target") && strcmp(nm, "build") && strcmp(nm, "dist"))
                walk_dir_rec(ctx, full, rel, cb, ud, depth + 1);
        } else if (S_ISREG(st.st_mode) && cb(full, rel, nm, ud) != 0) break;
    }
    closedir(dp);
}

static bool match_path_glob(const char *pat, const char *rel, const char *base) { return glob_match(pat, rel) || (!strchr(pat, '/') && glob_match(pat, base)); }
static int cmp_str_ptr(const void *a, const void *b) { return strcmp(*(const char *const *)a, *(const char *const *)b); }

typedef struct { const char *pat; char *items[GLOB_MAX_HITS]; size_t count; } GlobState;
static int glob_cb(const char *abs_p, const char *rel_p, const char *base_name, void *ud) {
    (void)abs_p; GlobState *gs = (GlobState *)ud;
    if (gs->count < GLOB_MAX_HITS && match_path_glob(gs->pat, rel_p, base_name)) gs->items[gs->count++] = bs_strdup(rel_p);
    return gs->count >= GLOB_MAX_HITS ? 1 : 0;
}

static int tool_glob(ToolContext *ctx, const Json *args, Buf *out) {
    const char *pat = json_str(args, "pattern", NULL), *raw_p = json_str(args, "path", NULL); char base[PATH_MAX];
    if (!pat || !pat[0]) { buf_puts(out, "glob requires pattern"); return -1; }
    if (check_deny(ctx, "glob", raw_p ? raw_p : pat, out) != 0 || resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    GlobState gs = {pat, {0}, 0}; walk_dir_rec(ctx, base, "", glob_cb, &gs, 0);
    if (!gs.count) { buf_puts(out, "(no matches)"); return 0; }
    qsort(gs.items, gs.count, sizeof(char *), cmp_str_ptr);
    for (size_t i = 0; i < gs.count; i++) { if (i) buf_push_c(out, '\n'); buf_puts(out, gs.items[i]); free(gs.items[i]); }
    return 0;
}
typedef struct { const char *pat, *file_glob; bool has_re, ci; regex_t re; size_t limit, hits; Buf *out; } GrepState;
static bool grep_line_match(GrepState *gs, const char *line) {
    if (gs->has_re) return regexec(&gs->re, line, 0, NULL, 0) == 0;
    if (!gs->ci) return strstr(line, gs->pat) != NULL;
    size_t pl = strlen(gs->pat); for (const char *p = line; *p; p++) if (!strncasecmp(p, gs->pat, pl)) return true;
    return false;
}
static int grep_file_cb(const char *abs_p, const char *rel_p, const char *base_name, void *ud) {
    GrepState *gs = (GrepState *)ud; if (gs->hits >= gs->limit) return 1;
    if (gs->file_glob && gs->file_glob[0] && !match_path_glob(gs->file_glob, rel_p, base_name)) return 0;
    struct stat st; if (stat(abs_p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > GREP_MAX_FILE) return 0;
    FILE *fp = fopen(abs_p, "rb"); if (!fp) return 0;
    unsigned char hdr[4096]; size_t nr = fread(hdr, 1, sizeof(hdr), fp);
    if (nr > 0 && memchr(hdr, '\0', nr) != NULL) { fclose(fp); return 0; }
    rewind(fp); char line[4096];
    for (size_t ln = 1; gs->hits < gs->limit && fgets(line, sizeof(line), fp); ln++) {
        size_t len = strlen(line); bool has_nl = (len > 0 && line[len - 1] == '\n');
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (grep_line_match(gs, line)) { if (gs->out->len) buf_push_c(gs->out, '\n'); buf_printf(gs->out, "%s:%zu: %s", rel_p, ln, line); gs->hits++; }
        if (!has_nl) { int ch; while ((ch = fgetc(fp)) != EOF && ch != '\n') {} }
    }
    fclose(fp); return gs->hits >= gs->limit ? 1 : 0;
}
static int tool_grep(ToolContext *ctx, const Json *args, Buf *out) {
    const char *pat = json_str(args, "pattern", NULL), *raw_p = json_str(args, "path", NULL); char base[PATH_MAX];
    if (!pat || !pat[0]) { buf_puts(out, "grep requires pattern"); return -1; }
    if (check_deny(ctx, "grep", raw_p ? raw_p : pat, out) != 0 || resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    GrepState gs; memset(&gs, 0, sizeof(gs));
    gs.pat = pat; gs.file_glob = json_str(args, "glob", NULL); gs.ci = json_bool(args, "case_insensitive", false);
    int64_t lim = json_i64(args, "limit", GREP_MAX_HITS); gs.limit = (lim > 0 && lim <= GREP_MAX_HITS) ? (size_t)lim : GREP_MAX_HITS; gs.out = out;
    gs.has_re = (regcomp(&gs.re, pat, REG_EXTENDED | REG_NOSUB | (gs.ci ? REG_ICASE : 0)) == 0);
    struct stat st; if (stat(base, &st) == 0 && S_ISREG(st.st_mode)) grep_file_cb(base, rel_or_abs(ctx, base), base, &gs); else walk_dir_rec(ctx, base, "", grep_file_cb, &gs, 0);
    if (gs.has_re) regfree(&gs.re);
    if (!out->len) buf_puts(out, "(no matches)");
    return 0;
}
static int tool_list_dir(ToolContext *ctx, const Json *args, Buf *out) {
    const char *raw_p = json_str(args, "path", NULL); char base[PATH_MAX];
    if (check_deny(ctx, "list_dir", raw_p ? raw_p : ".", out) != 0 || resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    DIR *dp = opendir(base); if (!dp) { buf_printf(out, "list_dir %s: %s", base, strerror(errno)); return -1; }
    size_t n = 0, cap = 64; char **rows = (char **)malloc(cap * sizeof(char *)); if (!rows) abort();
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *nm = ent->d_name; char full[PATH_MAX];
        if (!strcmp(nm, ".") || !strcmp(nm, "..") || !path_join2(full, sizeof(full), base, nm) || hidden_paths_match(&ctx->hidden, full)) continue;
        struct stat st; bool is_d = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        if (n >= cap) { cap *= 2; rows = (char **)realloc(rows, cap * sizeof(char *)); if (!rows) abort(); }
        size_t len = strlen(nm); rows[n] = (char *)malloc(len + 2); if (!rows[n]) abort();
        memcpy(rows[n], nm, len); rows[n][len] = is_d ? '/' : '\0'; rows[n][len + 1] = '\0'; n++;
    }
    closedir(dp); qsort(rows, n, sizeof(char *), cmp_str_ptr);
    for (size_t i = 0; i < n; i++) { if (i) buf_push_c(out, '\n'); buf_puts(out, rows[i]); free(rows[i]); }
    free(rows); return 0;
}

/* ---------- bash, skills, web ---------- */

static int tool_bash(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *cmd = json_str(args, "command", NULL), *wdir = json_str(args, "working_directory", NULL);
    if (!cmd || !cmd[0]) { buf_puts(out, "bash requires command"); return -1; }
    if (ctx->mode == MODE_PLAN) { buf_puts(out, "rejected: plan mode forbids bash"); return -1; }
    int64_t tmo = json_i64(args, "timeout_ms", 120000);
    if (tmo < 100) tmo = 100;
    if (tmo > 3600000) tmo = 3600000;
    char run_cwd[PATH_MAX]; if (resolve_and_check(ctx, (wdir && wdir[0]) ? wdir : NULL, run_cwd, sizeof(run_cwd), out) != 0) return -1;
    ShellAnalysis sa; shell_analyze(cmd, &sa); bool net_blk = sa.needs_network && !ctx->allow_net;
    if (net_blk && ctx->sandbox == SANDBOX_READ_ONLY) { buf_puts(out, "strict sandbox blocks network commands"); return -1; }
    if (authorize_tool(ctx, "bash", cmd, cmd, sa.reason, net_blk, false, sa.needs_approval || net_blk, sa.is_destructive || net_blk, out, out_declined) != 0) return -1;
    Buf cmd_out; buf_init(&cmd_out); int ec = 0;
    int rc = run_sandboxed_cmd(cmd, run_cwd, ctx->sandbox, ctx->allow_net && ctx->sandbox != SANDBOX_READ_ONLY, &ctx->hidden, (int)tmo, ctx->cancel_flag, &cmd_out, &ec);
    if (rc != 0) { buf_push(out, cmd_out.data, cmd_out.len); buf_free(&cmd_out); return -1; }
    if (ec != 0) buf_printf(out, "[exit %d]\n", ec);
    if (cmd_out.len) buf_push(out, cmd_out.data, cmd_out.len);
    buf_free(&cmd_out); return 0;
}
static char *parse_fm_field(const char *md, const char *key) {
    if (!md || strncmp(md, "---", 3)) return NULL;
    const char *p = md + 3; while (*p == '\r' || *p == '\n') p++;
    const char *end = strstr(p, "\n---"); if (!end) return NULL;
    size_t kl = strlen(key);
    while (p < end) {
        const char *nl = strchr(p, '\n'), *lend = (nl && nl < end) ? nl : end;
        if ((size_t)(lend - p) > kl + 1 && !strncmp(p, key, kl) && p[kl] == ':') {
            const char *v = p + kl + 1, *ve = lend;
            while (v < ve && (*v == ' ' || *v == '\t')) v++;
            while (ve > v && (ve[-1] == ' ' || ve[-1] == '\t' || ve[-1] == '\r')) ve--;
            if (ve - v >= 2 && ((v[0] == '\'' && ve[-1] == '\'') || (v[0] == '"' && ve[-1] == '"'))) { v++; ve--; }
            char *res = (char *)malloc((size_t)(ve - v) + 1); if (!res) abort();
            memcpy(res, v, (size_t)(ve - v)); res[ve - v] = '\0'; return res;
        }
        p = nl ? nl + 1 : end;
    }
    return NULL;
}
static void scan_skills_dir(const char *dir, SkillInfo **arr, size_t *n, size_t *cap) {
    DIR *dp = opendir(dir); if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char sub[PATH_MAX], sm[PATH_MAX]; struct stat st;
        if (!path_join2(sub, sizeof(sub), dir, ent->d_name) || !path_join2(sm, sizeof(sm), sub, "SKILL.md") || stat(sm, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        Buf b; buf_init(&b); if (read_file_buf(sm, 65536, &b) != 0) { buf_free(&b); continue; }
        char *name = parse_fm_field(b.data, "name"); if (!name || !name[0]) { free(name); name = bs_strdup(ent->d_name); }
        bool dup = false; for (size_t i = 0; i < *n; i++) if (!strcmp((*arr)[i].name, name)) { dup = true; break; }
        if (!dup) {
            char *desc = parse_fm_field(b.data, "description");
            if (*n >= *cap) { *cap = *cap ? *cap * 2 : 16; *arr = (SkillInfo *)realloc(*arr, *cap * sizeof(SkillInfo)); if (!*arr) abort(); }
            (*arr)[(*n)++] = (SkillInfo){name, desc ? desc : bs_strdup(""), bs_strdup(sm)};
        } else free(name);
        buf_free(&b);
    }
    closedir(dp);
}
int discover_skills(const char *cwd, bool include_agents_skills, SkillInfo **out, size_t *out_n) {
    if (!out || !out_n) return -1;
    *out = NULL; *out_n = 0; size_t cap = 0; BsPaths bp; bs_paths_get(&bp);
    char d[PATH_MAX]; const char *c = (cwd && cwd[0]) ? cwd : ".";
    if (path_join2(d, sizeof(d), c, ".bs/skills")) scan_skills_dir(d, out, out_n, &cap);
    if (include_agents_skills && path_join2(d, sizeof(d), c, ".agents/skills")) scan_skills_dir(d, out, out_n, &cap);
    if (path_join2(d, sizeof(d), bp.bs_home, "skills")) scan_skills_dir(d, out, out_n, &cap);
    if (include_agents_skills && path_join2(d, sizeof(d), bp.home, ".agents/skills")) scan_skills_dir(d, out, out_n, &cap);
    bool has_local = false; for (size_t i = 0; i < *out_n; i++) if (!strcmp((*out)[i].name, "bs-local")) has_local = true;
    if (!has_local) {
        *out = (SkillInfo *)realloc(*out, (*out_n + 1) * sizeof(SkillInfo)); if (!*out) abort();
        (*out)[(*out_n)++] = (SkillInfo){bs_strdup("bs-local"), bs_strdup("Configure local LLM servers with BS (providers, max_agents, prefix/KV cache, compaction)."), NULL};
    }
    return 0;
}
void free_skills(SkillInfo *s, size_t n) { if (!s) return; for (size_t i = 0; i < n; i++) { free(s[i].name); free(s[i].description); free(s[i].path); } free(s); }
static int tool_skill(ToolContext *ctx, const Json *args, Buf *out) {
    SkillInfo *sk = NULL; size_t n = 0; discover_skills(ctx->cwd, ctx->cfg && ctx->cfg->agents_skills, &sk, &n);
    const char *q = json_str(args, "name", NULL); int rc = 0;
    if (q && q[0]) {
        bool found = false;
        for (size_t i = 0; i < n; i++) if (!strcmp(sk[i].name, q)) {
            found = true;
            if (sk[i].path && read_file_buf(sk[i].path, 256U * 1024U, out) != 0) { buf_printf(out, "read %s failed", sk[i].path); rc = -1; }
            else if (!sk[i].path) buf_printf(out, "# %s\n\n%s\n", sk[i].name, sk[i].description);
            break;
        }
        if (!found) { buf_printf(out, "unknown skill %s", q); rc = -1; }
    } else for (size_t i = 0; i < n; i++) { if (i) buf_push_c(out, '\n'); buf_printf(out, "%s: %s", sk[i].name, sk[i].description); }
    free_skills(sk, n); return rc;
}

static int tool_web_search(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    if (!ctx->web_enabled) { buf_puts(out, "web_search is disabled"); return -1; }
    const char *q = json_str(args, "query", NULL); if (!q || !q[0]) { buf_puts(out, "web_search requires query"); return -1; }
    if (authorize_tool(ctx, "web_search", q, q, "web_search", true, false, false, false, out, out_declined) != 0) return -1;
    char *key = get_api_key(ctx->cfg, "openrouter"); if (!key || !key[0]) { free(key); buf_puts(out, "openrouter key missing"); return -1; }
    const char *wm = (ctx->cfg && ctx->cfg->web_model && ctx->cfg->web_model[0]) ? ctx->cfg->web_model : BS_DEFAULT_MODEL;
    char model[256]; size_t wl = strlen(wm); snprintf(model, sizeof(model), (wl >= 7 && !strcmp(wm + wl - 7, ":online")) ? "%s" : "%s:online", wm);
    Buf body; buf_init(&body); buf_puts(&body, "{\"model\":"); jstr_n(&body, model, strlen(model));
    buf_puts(&body, ",\"messages\":[{\"role\":\"user\",\"content\":"); jstr_n(&body, q, strlen(q)); buf_puts(&body, "}]}");
    char auth[512]; snprintf(auth, sizeof(auth), "Bearer %s", key); free(key);
    HttpHeader hdrs[2] = {{"Authorization", auth}, {"Content-Type", "application/json"}}; HttpResponse resp;
    int rc = http_request("POST", BS_OPENROUTER_BASE "/chat/completions", hdrs, 2, body.data, body.len, NULL, 30000, &resp); buf_free(&body);
    if (rc != 0 || resp.status < 200 || resp.status >= 300) { buf_printf(out, "web_search HTTP %d", resp.status); http_response_free(&resp); return -1; }
    Arena a; arena_init(&a, 8192); Json *root = json_parse(&a, resp.body.data ? resp.body.data : "", resp.body.len, NULL, 0), *ch = json_get(root, "choices");
    const char *ans = (ch && ch->kind == J_ARR && ch->u.arr.len) ? json_str(json_get(ch->u.arr.items[0], "message"), "content", NULL) : NULL;
    buf_puts(out, ans ? ans : "(no answer)"); arena_free(&a); http_response_free(&resp); return 0;
}

static int tool_web_fetch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    if (!ctx->web_enabled) { buf_puts(out, "web_fetch is disabled"); return -1; }
    const char *u = json_str(args, "url", NULL); if (!u || !u[0]) { buf_puts(out, "web_fetch requires url"); return -1; }
    if (authorize_tool(ctx, "web_fetch", u, u, "web_fetch", true, false, false, false, out, out_declined) != 0) return -1;
    HttpResponse resp; if (http_request("GET", u, NULL, 0, NULL, 0, NULL, 15000, &resp) != 0 || resp.status < 200 || resp.status >= 300) { buf_printf(out, "web_fetch HTTP %d", resp.status); http_response_free(&resp); return -1; }
    const char *raw = resp.body.data ? resp.body.data : "";
    if (resp.content_type && strcasestr(resp.content_type, "html")) {
        bool in_tag = false, skip = false, ws = true;
        for (size_t i = 0; i < resp.body.len && out->len < WEB_FETCH_MAX; i++) {
            char c = raw[i];
            if (!in_tag && c == '<') { in_tag = true; if (i + 7 <= resp.body.len && (!strncasecmp(raw + i, "<script", 7) || !strncasecmp(raw + i, "<style", 6))) skip = true; else if (i + 8 <= resp.body.len && (!strncasecmp(raw + i, "</script", 8) || !strncasecmp(raw + i, "</style", 7))) skip = false; }
            else if (in_tag) { if (c == '>') in_tag = false; }
            else if (!skip) { if (isspace((unsigned char)c)) { if (!ws) { buf_push_c(out, c == '\n' ? '\n' : ' '); ws = true; } } else { buf_push_c(out, c); ws = false; } }
        }
    } else if (resp.body.len) buf_push(out, raw, resp.body.len < WEB_FETCH_MAX ? resp.body.len : WEB_FETCH_MAX);
    http_response_free(&resp); return 0;
}

typedef struct { pid_t pid; int in_fd, out_fd; uint64_t next_id; char cwd[PATH_MAX]; ptc_tool_dispatch_fn cb; void *cb_ctx; Buf rx; } PtcRunner;
static const char PTC_WORKER_PY[] =
    "import ast,asyncio,contextlib,io,json,sys,threading,traceback\n_in,_out,_lk=sys.stdin,sys.stdout,threading.Lock()\n"
    "class ToolCallError(Exception):\n def __init__(s,t,m): super().__init__(m); s.toolName=s.tool_name=t; s.message=m\n"
    "def _send(o):\n with _lk: _out.write(json.dumps(o,default=str)+'\\n'); _out.flush()\n"
    "def _args(a,k):\n if len(a)==1 and not k: return a[0]\n if not a and k: return k\n if not a and not k: return {}\n if len(a)==1 and isinstance(a[0],dict): return {**a[0],**k}\n raise TypeError('dict or kwargs expected')\n"
    "def _comp(c):\n t=ast.parse(c,'<run_code>','exec')\n if not t.body: t.body=[ast.Pass()]\n elif isinstance(t.body[-1],ast.Expr): t.body[-1]=ast.Return(value=t.body[-1].value)\n m=ast.parse('async def __f__(tools,ToolCallError,asyncio):\\n pass\\n',mode='exec'); m.body[0].body=t.body; ast.fix_missing_locations(m); ns={}; exec(compile(m,'<run_code>','exec'),ns,ns); return ns['__f__']\n"
    "async def _main():\n loop,q,pend,st=asyncio.get_running_loop(),asyncio.Queue(),{},{'q':0,'c':0,'m':0}\n def _rd():\n  for r in _in:\n   s=r.strip()\n   if not s: continue\n   try: m=json.loads(s)\n   except Exception: continue\n   i=m.get('id')\n   if i is not None and i in pend: f,tn=pend.pop(i); loop.call_soon_threadsafe(lambda f=f,m=m,tn=tn: None if f.done() else (f.set_exception(ToolCallError(tn,m['error'].get('message','err') if isinstance(m['error'],dict) else str(m['error']))) if m.get('error') is not None else f.set_result(m.get('result'))))\n   else: loop.call_soon_threadsafe(q.put_nowait,m)\n  loop.call_soon_threadsafe(q.put_nowait,None)\n threading.Thread(target=_rd,daemon=True).start()\n class _T:\n  def _call(s,n):\n   async def _fn(*a,**k):\n    st['c']+=1\n    if st['m']>0 and st['c']>st['m']: raise ToolCallError(n,'limit exceeded')\n    st['q']+=1; cid=f'c{st[\"q\"]}'; f=loop.create_future(); pend[cid]=(f,n)\n    _send({'jsonrpc':'2.0','id':cid,'method':'tool/call','params':{'name':n,'arguments':_args(a,k)}}); return await f\n   return _fn\n  def __getattr__(s,n):\n   if n.startswith('__') and n.endswith('__'): raise AttributeError(n)\n   return s._call(n)\n  def __getitem__(s,n): return s._call(str(n))\n tools=_T()\n while (m:=await q.get()) is not None:\n  i,mt=m.get('id'),m.get('method')\n  if mt=='shutdown': _send({'jsonrpc':'2.0','id':i,'result':{'ok':True}}); break\n  if mt!='run': _send({'jsonrpc':'2.0','id':i,'error':{'code':-32601,'message':f'unknown {mt}'}}); continue\n  p=m.get('params') or {}; st['c']=0; st['m']=int(p.get('max_calls') or 0); ob,eb=io.StringIO(),io.StringIO()\n  try:\n   fn=_comp(p.get('code',''))\n   with contextlib.redirect_stdout(ob),contextlib.redirect_stderr(eb): v=await asyncio.wait_for(fn(tools,ToolCallError,asyncio),timeout=float(p.get('timeout_ms') or 30000)/1000.0)\n   try: json.dumps(v); sv=v\n   except TypeError: sv=str(v)\n   _send({'jsonrpc':'2.0','id':i,'result':{'ok':True,'value':sv,'stdout':ob.getvalue(),'stderr':eb.getvalue(),'calls':st['c']}})\n  except Exception: _send({'jsonrpc':'2.0','id':i,'result':{'ok':False,'value':None,'stdout':ob.getvalue(),'stderr':eb.getvalue(),'error':traceback.format_exc(),'calls':st['c']}})\nasyncio.run(_main())\n";

static int write_all_fd(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    for (size_t off = 0; off < len; ) { ssize_t nw = write(fd, p + off, len - off); if (nw > 0) off += (size_t)nw; else if (nw < 0 && errno == EINTR) continue; else return -1; }
    return 0;
}
static void ptc_kill_child(PtcRunner *r) {
    if (r->in_fd >= 0) { close(r->in_fd); r->in_fd = -1; }
    if (r->out_fd >= 0) { close(r->out_fd); r->out_fd = -1; }
    if (r->pid > 0) { kill(r->pid, SIGKILL); while (waitpid(r->pid, NULL, 0) < 0 && errno == EINTR) {} r->pid = -1; }
    buf_clear(&r->rx);
}
static int ptc_ensure_started(PtcRunner *r) {
    if (r->pid > 0) { int st = 0; if (waitpid(r->pid, &st, WNOHANG) == 0) return 0; ptc_kill_child(r); }
    char py[PATH_MAX]; if (!find_in_path("python3", py, sizeof(py))) return -1;
    int ip[2], op[2]; if (pipe(ip) != 0) return -1;
    if (pipe(op) != 0) { close(ip[0]); close(ip[1]); return -1; }
    char **envp = build_sanitized_env(); pid_t pid = fork();
    if (pid < 0) { close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); free_env_list(envp); return -1; }
    if (pid == 0) {
        dup2(ip[0], STDIN_FILENO); dup2(op[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY); if (dn >= 0) { dup2(dn, STDERR_FILENO); if (dn > STDERR_FILENO) close(dn); }
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); if (r->cwd[0] && chdir(r->cwd) != 0) {}
        char *av[] = {py, (char *)"-u", (char *)"-c", (char *)PTC_WORKER_PY, NULL}; execve(py, av, envp); _exit(127);
    }
    free_env_list(envp); close(ip[0]); close(op[1]); fcntl(ip[1], F_SETFD, FD_CLOEXEC); fcntl(op[0], F_SETFD, FD_CLOEXEC);
    int fl = fcntl(op[0], F_GETFL, 0); if (fl >= 0) fcntl(op[0], F_SETFL, fl | O_NONBLOCK);
    r->pid = pid; r->in_fd = ip[1]; r->out_fd = op[0]; return 0;
}
void *ptc_start(const char *cwd, ptc_tool_dispatch_fn cb, void *cb_ctx) {
    PtcRunner *r = (PtcRunner *)calloc(1, sizeof(PtcRunner)); if (!r) abort();
    r->pid = -1; r->in_fd = -1; r->out_fd = -1; r->next_id = 1; r->cb = cb; r->cb_ctx = cb_ctx;
    if (cwd && cwd[0]) snprintf(r->cwd, sizeof(r->cwd), "%s", cwd);
    buf_init(&r->rx); return r;
}
void ptc_stop(void *runner) {
    PtcRunner *r = (PtcRunner *)runner; if (!r) return;
    if (r->pid > 0 && r->in_fd >= 0) {
        char bye[128]; int n = snprintf(bye, sizeof(bye), "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"shutdown\"}\n", (unsigned long long)r->next_id++);
        if (n > 0) (void)write_all_fd(r->in_fd, bye, (size_t)n);
        close(r->in_fd); r->in_fd = -1; struct pollfd pfd = {r->out_fd, POLLIN, 0}; (void)poll(&pfd, 1, 200);
    }
    ptc_kill_child(r); buf_free(&r->rx); free(r);
}
int ptc_run(void *runner, const char *code, int timeout_ms, Buf *out) {
    PtcRunner *r = (PtcRunner *)runner; if (!r || !code || !out) return -1;
    if (ptc_ensure_started(r) != 0) { buf_puts(out, "PTC python3 unavailable"); return -1; }
    int tmo = timeout_ms > 100 ? timeout_ms : PTC_DEF_TIMEOUT_MS;
    if (tmo > 3600000) tmo = 3600000;
    uint64_t rid = r->next_id++;
    Buf req; buf_init(&req); buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"run\",\"params\":{\"code\":", (unsigned long long)rid);
    jstr_n(&req, code, strlen(code)); buf_printf(&req, ",\"timeout_ms\":%d,\"max_calls\":%d}}\n", tmo, PTC_MAX_CALLS);
    int wrc = write_all_fd(r->in_fd, req.data, req.len); buf_free(&req);
    if (wrc != 0) { ptc_kill_child(r); buf_puts(out, "PTC write failed"); return -1; }
    uint64_t deadline = now_ms() + (uint64_t)tmo + 2000;
    for (;;) {
        char *nl = r->rx.data ? (char *)memchr(r->rx.data, '\n', r->rx.len) : NULL;
        if (!nl) {
            uint64_t cur = now_ms(); if (cur >= deadline) { ptc_kill_child(r); buf_puts(out, "PTC timed out"); return -1; }
            uint64_t rem = deadline - cur; int poll_ms = (rem > 3600000ULL) ? 3600000 : (int)rem;
            struct pollfd pfd = {r->out_fd, POLLIN, 0}; int pr = poll(&pfd, 1, poll_ms);
            if (pr < 0) { if (errno == EINTR) continue; ptc_kill_child(r); return -1; }
            if (!pr) continue;
            char tmp[4096]; ssize_t nr = read(r->out_fd, tmp, sizeof(tmp));
            if (nr > 0) buf_push(&r->rx, tmp, (size_t)nr);
            else if (!nr || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { ptc_kill_child(r); buf_puts(out, "PTC worker exited"); return -1; }
            continue;
        }
        size_t llen = (size_t)(nl - r->rx.data); Arena a; arena_init(&a, 8192);
        Json *msg = json_parse(&a, r->rx.data, llen, NULL, 0);
        memmove(r->rx.data, nl + 1, r->rx.len - (llen + 1)); r->rx.len -= (llen + 1);
        if (!msg) { arena_free(&a); continue; }
        const char *mt = json_str(msg, "method", NULL);
        if (mt && !strcmp(mt, "tool/call")) {
            Json *cid = json_get(msg, "id"), *prm = json_get(msg, "params"), *ta = json_get(prm, "arguments");
            Buf ab, tb, resp; buf_init(&ab); buf_init(&tb); buf_init(&resp);
            if (ta) json_write(&ab, ta); else buf_puts(&ab, "{}");
            int trc = r->cb ? r->cb(json_str(prm, "name", ""), ab.data, &tb, r->cb_ctx) : -1;
            buf_puts(&resp, "{\"jsonrpc\":\"2.0\",\"id\":"); if (cid) json_write(&resp, cid); else buf_puts(&resp, "null");
            if (!trc) { buf_puts(&resp, ",\"result\":"); jstr_n(&resp, tb.data ? tb.data : "", tb.len); }
            else { buf_puts(&resp, ",\"error\":{\"code\":-32000,\"message\":"); jstr_n(&resp, tb.data && tb.len ? tb.data : "tool error", tb.data && tb.len ? tb.len : 10); buf_push_c(&resp, '}'); }
            buf_puts(&resp, "}\n");
            int twrc = write_all_fd(r->in_fd, resp.data, resp.len); buf_free(&ab); buf_free(&tb); buf_free(&resp); arena_free(&a);
            if (twrc != 0) { ptc_kill_child(r); buf_puts(out, "PTC tool reply failed"); return -1; }
            continue;
        }
        if ((uint64_t)json_i64(msg, "id", -1) == rid) {
            Json *err = json_get(msg, "error"), *res = json_get(msg, "result"); int rc = -1;
            if (err) buf_puts(out, json_str(err, "message", "PTC error"));
            else if (res) {
                const char *so = json_str(res, "stdout", ""), *se = json_str(res, "stderr", "");
                if (so[0]) buf_printf(out, "%s\n", so);
                if (se[0]) buf_printf(out, "[stderr]\n%s\n", se);
                if (json_bool(res, "ok", false)) { Json *v = json_get(res, "value"); if (v && v->kind != J_NULL) { if (v->kind == J_STR) buf_puts(out, v->u.str.s); else json_write(out, v); } }
                else buf_puts(out, json_str(res, "error", "run_code failed"));
                if (!out->len) buf_puts(out, "(run_code completed with no output)");
                rc = 0;
            } else buf_puts(out, "PTC missing result");
            arena_free(&a); return rc;
        }
        arena_free(&a);
    }
}
static int ptc_builtin_dispatch(const char *name, const char *args_json, Buf *out, void *vctx) {
    if (!strcmp(name, "run_code")) { buf_puts(out, "nested run_code is not allowed"); return -1; }
    bool declined = false; return run_builtin_tool((ToolContext *)vctx, name, args_json, out, &declined);
}
int run_builtin_tool(ToolContext *ctx, const char *name, const char *args_json, Buf *out, bool *out_declined) {
    if (out_declined) *out_declined = false;
    if (!ctx || !name || !out) return -1;
    buf_clear(out); const char *norm = name;
    if (!strcmp(name, "str_replace") || !strcmp(name, "str_replace_editor")) norm = "edit";
    else if (!strcmp(name, "shell") || !strcmp(name, "run_command")) norm = "bash";
    else if (!strcmp(name, "ls")) norm = "list_dir";
    Arena a; arena_init(&a, 8192); char jerr[128] = {0}; const char *js = (args_json && args_json[0]) ? args_json : "{}";
    Json *args = json_parse(&a, js, strlen(js), jerr, sizeof(jerr));
    if (!args || args->kind != J_OBJ) { buf_printf(out, "invalid JSON: %s", jerr[0] ? jerr : "object expected"); arena_free(&a); return -1; }
    int rc = -1;
    if (!strcmp(norm, "read")) rc = tool_read(ctx, args, out);
    else if (!strcmp(norm, "write")) rc = tool_write(ctx, args, out, out_declined);
    else if (!strcmp(norm, "edit")) rc = tool_edit(ctx, args, out, out_declined);
    else if (!strcmp(norm, "apply_patch")) rc = tool_apply_patch(ctx, args, out, out_declined);
    else if (!strcmp(norm, "glob")) rc = tool_glob(ctx, args, out);
    else if (!strcmp(norm, "grep")) rc = tool_grep(ctx, args, out);
    else if (!strcmp(norm, "list_dir")) rc = tool_list_dir(ctx, args, out);
    else if (!strcmp(norm, "bash")) rc = tool_bash(ctx, args, out, out_declined);
    else if (!strcmp(norm, "todo_write")) {
        Json *todos = json_get(args, "todos");
        if (!todos || todos->kind != J_ARR) buf_puts(out, "todo_write requires todos array");
        else { Buf s; buf_init(&s); json_write(&s, todos); free(ctx->todos_json); ctx->todos_json = buf_take(&s, NULL); buf_printf(out, "updated %zu todo item(s)", todos->u.arr.len); rc = 0; }
    } else if (!strcmp(norm, "skill")) rc = tool_skill(ctx, args, out);
    else if (!strcmp(norm, "web_search")) rc = tool_web_search(ctx, args, out, out_declined);
    else if (!strcmp(norm, "web_fetch")) rc = tool_web_fetch(ctx, args, out, out_declined);
    else if (!strcmp(norm, "run_code")) {
        const char *code = json_str(args, "code", NULL);
        if (!code) buf_puts(out, "run_code requires code");
        else { if (!ctx->ptc_runner) ctx->ptc_runner = ptc_start(ctx->cwd, ptc_builtin_dispatch, ctx); rc = ptc_run(ctx->ptc_runner, code, (int)json_i64(args, "timeout_ms", PTC_DEF_TIMEOUT_MS), out); }
    } else buf_printf(out, "unknown tool %s", norm);
    arena_free(&a); return rc;
}
static int run_git(const char *cwd, char *const argv[], Buf *out) {
    int pfd[2]; if (pipe(pfd) != 0) return -1;
    pid_t pid = fork(); if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) { dup2(pfd[1], STDOUT_FILENO); dup2(pfd[1], STDERR_FILENO); close(pfd[0]); close(pfd[1]); if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127); execvp("git", argv); _exit(127); }
    close(pfd[1]); buf_clear(out); char tmp[1024]; ssize_t nr;
    while ((nr = read(pfd[0], tmp, sizeof(tmp))) > 0) buf_push(out, tmp, (size_t)nr);
    close(pfd[0]); int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}
static void worktree_base_dir(const char *root, char *out, size_t cap) {
    char copy[PATH_MAX]; snprintf(copy, sizeof(copy), "%s", root);
    char *sl = strrchr(copy, '/'); const char *rn = (sl && sl[1]) ? sl + 1 : "repo";
    Buf b; buf_init(&b);
    if (sl && sl != copy) { *sl = '\0'; buf_printf(&b, "%s/%s-worktrees", copy, rn); }
    else buf_printf(&b, "%s-worktrees", root);
    snprintf(out, cap, "%s", b.data ? b.data : "");
    buf_free(&b);
}
static int git_wt_rm(const char *root, const char *target, bool force, Buf *out) {
    char *av[6]; int k = 0; av[k++] = (char *)"git"; av[k++] = (char *)"worktree"; av[k++] = (char *)"remove";
    if (force) av[k++] = (char *)"--force";
    av[k++] = (char *)target; av[k] = NULL;
    return run_git(root, av, out);
}
static int git_repo_root(char *root, size_t cap) {
    Buf out; buf_init(&out);
    char *rav0[] = {(char *)"git", (char *)"rev-parse", (char *)"--show-toplevel", NULL};
    int rc = -1;
    if (run_git(NULL, rav0, &out) == 0 && out.data) {
        trim_ascii(out.data);
        if (out.data[0]) { snprintf(root, cap, "%s", out.data); rc = 0; }
    }
    buf_free(&out);
    return rc;
}
static int worktree_create_in_root(const char *root, const char *name, const char *ref,
                                   char *out_path, size_t cap, char *out_branch, size_t bcap) {
    char slug[128], base[PATH_MAX], dir[PATH_MAX], branch[160];
    if (name && name[0]) {
        if (strlen(name) >= sizeof(slug)) { fprintf(stderr, "invalid worktree name: %s\n", name); return -1; }
        snprintf(slug, sizeof(slug), "%s", name);
    } else {
        char rnd[9]; gen_random_hex(4, rnd); snprintf(slug, sizeof(slug), "bs-%s", rnd);
    }
    for (size_t i = 0; slug[i]; i++) {
        if (!isalnum((unsigned char)slug[i]) && slug[i] != '-' && slug[i] != '_') {
            fprintf(stderr, "invalid worktree name: %s\n", slug); return -1;
        }
    }
    worktree_base_dir(root, base, sizeof(base)); ensure_dir_p(base, 0755);
    if (!path_join2(dir, sizeof(dir), base, slug)) return -1;
    snprintf(branch, sizeof(branch), "bs/%s", slug);
    const char *use_ref = (ref && ref[0]) ? ref : "HEAD";
    Buf out; buf_init(&out);
    char *av[] = {(char *)"git", (char *)"worktree", (char *)"add", (char *)"-b", branch, dir, (char *)use_ref, NULL};
    int grc = run_git(root, av, &out);
    if (grc != 0) { fprintf(stderr, "%s\n", out.data ? out.data : "create failed"); buf_free(&out); return -1; }
    buf_free(&out);
    if (out_path && cap > 0) {
        if (strlen(dir) >= cap) return -1;
        snprintf(out_path, cap, "%s", dir);
    }
    if (out_branch && bcap > 0) snprintf(out_branch, bcap, "%s", branch);
    return 0;
}
int worktree_create_dir(const char *name, const char *ref, char *out_path, size_t cap) {
    if (!out_path || cap == 0) return -1;
    out_path[0] = '\0';
    char root[PATH_MAX] = "";
    if (git_repo_root(root, sizeof(root)) != 0) {
        fprintf(stderr, "%s: not inside a git repository\n", BS_COMMAND);
        return -1;
    }
    return worktree_create_in_root(root, name, ref, out_path, cap, NULL, 0);
}
int worktree_cli(int argc, char **argv) {
    const char *op = (argc > 0) ? argv[0] : "list"; char root[PATH_MAX] = ""; Buf out; buf_init(&out);
    if (git_repo_root(root, sizeof(root)) != 0) { fprintf(stderr, "%s: not inside a git repository\n", BS_COMMAND); buf_free(&out); return 1; }
    int rc = 0;
    if (!strcmp(op, "list") || !strcmp(op, "show")) {
        char *av[] = {(char *)"git", (char *)"worktree", (char *)"list", (char *)"--porcelain", NULL};
        if (run_git(root, av, &out) != 0) { fprintf(stderr, "%s\n", out.data ? out.data : "git failed"); rc = 1; }
        else if (out.data) {
            char wp[PATH_MAX] = "", hd[64] = "", br[128] = "";
            for (char *p = out.data; ; ) {
                char *nl = strchr(p, '\n'); if (nl) *nl = '\0';
                if (!p[0] && wp[0]) { printf("%-40s %-18s %s\n", wp, br, hd); wp[0] = hd[0] = br[0] = '\0'; }
                else if (!strncmp(p, "worktree ", 9)) snprintf(wp, sizeof(wp), "%s", p + 9);
                else if (!strncmp(p, "HEAD ", 5)) snprintf(hd, sizeof(hd), "%s", p + 5);
                else if (!strncmp(p, "branch ", 7)) snprintf(br, sizeof(br), "%s", !strncmp(p + 7, "refs/heads/", 11) ? p + 18 : p + 7);
                if (!nl) break;
                p = nl + 1;
            }
            if (wp[0]) printf("%-40s %-18s %s\n", wp, br, hd);
        }
    } else if (!strcmp(op, "create")) {
        const char *name = NULL, *ref = "HEAD";
        for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "--worktree-ref") && i + 1 < argc) ref = argv[++i]; else if (argv[i][0] != '-' && !name) name = argv[i]; }
        char dir[PATH_MAX], branch[160];
        if (worktree_create_in_root(root, name, ref, dir, sizeof(dir), branch, sizeof(branch)) != 0) rc = 1;
        else printf("%s (%s)\n", dir, branch);
    } else if (!strcmp(op, "rm") || !strcmp(op, "remove")) {
        const char *target = NULL; bool force = false;
        for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = true; else if (!target) target = argv[i]; }
        if (!target) { fprintf(stderr, "usage: worktree rm <target> [-f]\n"); buf_free(&out); return 1; }
        if (git_wt_rm(root, target, force, &out) != 0) { fprintf(stderr, "%s\n", out.data ? out.data : "remove failed"); rc = 1; } else printf("removed worktree %s\n", target);
    } else if (!strcmp(op, "gc") || !strcmp(op, "prune")) {
        long max_age = 168; bool dry = false, force = false;
        for (int i = 1; i < argc; i++) { if (!strcmp(argv[i], "--max-age") && i + 1 < argc) max_age = strtol(argv[++i], NULL, 10); else if (!strcmp(argv[i], "--dry-run")) dry = true; else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = true; }
        char base[PATH_MAX]; worktree_base_dir(root, base, sizeof(base)); size_t blen = strlen(base), pruned = 0; time_t cutoff = time(NULL) - (time_t)(max_age * 3600);
        char *lav[] = {(char *)"git", (char *)"worktree", (char *)"list", (char *)"--porcelain", NULL};
        if (run_git(root, lav, &out) == 0 && out.data) {
            for (char *p = out.data; ; ) {
                char *nl = strchr(p, '\n'); if (nl) *nl = '\0';
                if (!strncmp(p, "worktree ", 9)) {
                    const char *wp = p + 9; struct stat st;
                    if (!strncmp(wp, base, blen) && wp[blen] == '/' && (max_age == 0 || (stat(wp, &st) == 0 ? st.st_mtime : 0) < cutoff)) {
                        if (dry) { printf("would prune %s\n", wp); pruned++; }
                        else { Buf rb; buf_init(&rb); if (git_wt_rm(root, wp, force, &rb) == 0) pruned++; buf_free(&rb); }
                    }
                }
                if (!nl) break;
                p = nl + 1;
            }
        }
        if (!dry) { char *pav[] = {(char *)"git", (char *)"worktree", (char *)"prune", NULL}; run_git(root, pav, &out); }
        printf("pruned %zu worktree(s)\n", pruned);
    } else { fprintf(stderr, "unknown worktree subcommand %s\n", op); rc = 1; }
    buf_free(&out); return rc;
}
