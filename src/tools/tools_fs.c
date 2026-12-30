#include "bs_agent.h"
#include <regex.h>

#define READ_DEF_LIMIT 200
#define READ_MAX_BYTES (128U * 1024U)
#define GLOB_MAX_HITS  500
#define GREP_MAX_FILE  2000000LL
#define GREP_MAX_HITS  200

static int parent_dir_ensure(const char *abs_path) {
    char p[PATH_MAX]; snprintf(p, sizeof(p), "%s", abs_path);
    char *sl = strrchr(p, '/'); if (!sl || sl == p) return 0;
    *sl = '\0'; return ensure_dir_p(p, 0755);
}

static size_t count_lines(const char *s) {
    if (!s || !s[0]) return 0;
    size_t n = 0; for (const char *p = s; *p; p++) if (*p == '\n') n++;
    return n + (s[strlen(s) - 1] != '\n' ? 1 : 0);
}

static bool sniff_is_binary(const unsigned char *u, size_t n) {
    size_t bad = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = u[i];
        if (c == 0) return true;
        if (c < 0x20 && c != '\t' && c != '\n' && c != '\r') bad++;
    }
    return n > 0 && (bad * 10 > n * 3);
}

int tools_read(ToolContext *ctx, const Json *args, Buf *out) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL));
    if (!raw || !raw[0]) { buf_puts(out, "read requires path"); return -1; }
    char abs[PATH_MAX];
    if (tools_check_deny(ctx, "read", raw, out) != 0 ||
        tools_resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    int64_t off = json_i64(args, "offset", 1), lim = json_i64(args, "limit", READ_DEF_LIMIT);
    if (off < 1) off = 1;
    if (lim < 1) lim = READ_DEF_LIMIT;
    struct stat st;
    if (stat(abs, &st) != 0 || !S_ISREG(st.st_mode)) { buf_printf(out, "read %s: not a regular file", abs); return -1; }
    FILE *fp = fopen(abs, "rb");
    if (!fp) { buf_printf(out, "read %s: %s", abs, strerror(errno)); return -1; }
    unsigned char peek[4096];
    size_t pn = fread(peek, 1, sizeof(peek), fp);
    long long fsz = (long long)st.st_size;
    const char *mime = bs_sniff_media_mime(peek, pn);
    if (mime && !strncmp(mime, "image/", 6)) {
        fclose(fp); snprintf(ctx->last_screenshot, sizeof(ctx->last_screenshot), "%s", abs);
        buf_printf(out, "[image attached for visual inspection: %s (%lld bytes)]", tools_rel_or_abs(ctx, abs), fsz);
        return 0;
    }
    if (sniff_is_binary(peek, pn)) {
        fclose(fp);
        buf_printf(out, "[binary file: %s (%lld bytes) -- not UTF-8 text; inspect with file/xxd/strings via bash]",
                   tools_rel_or_abs(ctx, abs), fsz);
        return 0;
    }
    rewind(fp);
    char chunk[4096];
    size_t lineno = 1, emitted = 0;
    bool at_sol = true, more = false;
    while (fgets(chunk, sizeof(chunk), fp)) {
        size_t clen = strlen(chunk);
        bool has_nl = (clen > 0 && chunk[clen - 1] == '\n');
        if (lineno >= (size_t)off) {
            if (emitted >= (size_t)lim || out->len >= READ_MAX_BYTES) { more = true; break; }
            if (at_sol) buf_printf(out, "%5zu | ", lineno);
            size_t room = (out->len < READ_MAX_BYTES) ? (READ_MAX_BYTES - out->len) : 0;
            size_t take = clen < room ? clen : room;
            buf_push(out, chunk, take);
            if (take < clen) { more = true; break; }
            if (has_nl) emitted++;
        }
        if (has_nl) { lineno++; at_sol = true; } else at_sol = false;
    }
    fclose(fp);
    if (!at_sol && lineno >= (size_t)off && emitted < (size_t)lim && out->len < READ_MAX_BYTES) buf_push_c(out, '\n');
    size_t total_lines = at_sol ? (lineno - 1) : lineno;
    if (out->len == 0 && !more && (size_t)off > total_lines) buf_printf(out, "[EOF: file has %zu lines]", total_lines);
    if (more) buf_puts(out, "... (truncated)\n");
    return 0;
}

int tools_write(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL));
    const char *content = json_str(args, "content", NULL);
    if (!raw || !raw[0] || !content) { buf_puts(out, "write requires path and content"); return -1; }
    char abs[PATH_MAX];
    if (tools_resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    if (tools_authorize(ctx, "write", raw, raw, "writes file",
                        false, true, false, false, out, out_declined) != 0) return -1;
    struct stat st;
    bool existed = (stat(abs, &st) == 0);
    mode_t mode = existed ? (st.st_mode & 0777) : 0644;
    if (parent_dir_ensure(abs) != 0 || write_atomic(abs, content, strlen(content), mode) != 0) {
        buf_printf(out, "write %s: %s", abs, strerror(errno));
        return -1;
    }
    buf_printf(out, "%s %s (%zu lines)", existed ? "Wrote" : "Created",
               tools_rel_or_abs(ctx, abs), count_lines(content));
    return 0;
}

static void emit_diff_lines(Buf *out, char sign, const char *s, size_t max_lines) {
    size_t n = 0;
    for (const char *p = s; *p && n < max_lines; ) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        buf_printf(out, "%c %.*s\n", sign, (int)len, p);
        n++;
        if (!nl) break;
        p = nl + 1;
    }
}

int tools_edit(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *raw = json_str(args, "path", json_str(args, "file_path", NULL));
    const char *old_s = json_str(args, "old_string", json_str(args, "old_str", NULL));
    const char *new_s = json_str(args, "new_string", json_str(args, "new_str", NULL));
    bool rep_all = json_bool(args, "replace_all", false);
    char abs[PATH_MAX];
    if (!raw || !raw[0] || !old_s || !new_s) { buf_puts(out, "edit requires path, old_string, new_string"); return -1; }
    if (tools_resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0) return -1;
    Buf before, after, preview; buf_init(&before); buf_init(&after); buf_init(&preview);
    if (read_file_buf(abs, 8U * 1024U * 1024U, &before) != 0) { buf_free(&before); buf_printf(out, "edit %s: %s", abs, strerror(errno)); return -1; }
    if (before.len && memchr(before.data, '\0', before.len)) { buf_free(&before); buf_printf(out, "edit %s: binary file contains embedded NUL", abs); return -1; }
    struct stat st; mode_t mode = (stat(abs, &st) == 0) ? (st.st_mode & 0777) : 0644;
    const char *src = before.data ? before.data : "";
    const char *hit = old_s[0] ? strstr(src, old_s) : NULL;
    if (!hit) { buf_free(&before); buf_printf(out, "old_string not found in %s", abs); return -1; }
    buf_printf(&preview, "- %s\n+ %s", old_s, new_s);
    int auth = tools_authorize(ctx, "edit", raw, raw, preview.data,
                               false, true, false, false, out, out_declined);
    buf_free(&preview);
    if (auth != 0) { buf_free(&before); return -1; }
    size_t ol = strlen(old_s), nl = strlen(new_s), reps = 0;
    const char *cur = src;
    while (hit) {
        buf_push(&after, cur, (size_t)(hit - cur));
        buf_push(&after, new_s, nl);
        cur = hit + ol;
        reps++;
        hit = rep_all ? strstr(cur, old_s) : NULL;
    }
    buf_puts(&after, cur);
    int wrc = write_atomic(abs, after.data ? after.data : "", after.len, mode);
    buf_free(&before); buf_free(&after);
    if (wrc != 0) { buf_printf(out, "write %s: %s", abs, strerror(errno)); return -1; }
    size_t dn = count_lines(old_s) * reps, an = count_lines(new_s) * reps;
    buf_printf(out, "Updated %s (+%zu/-%zu)\n@@ -%zu +%zu @@\n",
               tools_rel_or_abs(ctx, abs), an, dn, dn, an);
    emit_diff_lines(out, '-', old_s, 20);
    emit_diff_lines(out, '+', new_s, 20);
    return 0;
}

static const char *next_line_buf(const char *p, Buf *line) {
    if (!p || !*p) return NULL;
    const char *nl = strchr(p, '\n');
    size_t len = nl ? (size_t)(nl - p) : strlen(p);
    while (len > 0 && p[len - 1] == '\r') len--;
    buf_clear(line); buf_push(line, p, len);
    return nl ? nl + 1 : p + strlen(p);
}

static int patch_update_file(const char *abs, const char **cursor, Buf *out) {
    Buf text, line; buf_init(&text); buf_init(&line);
    if (read_file_buf(abs, 8U * 1024U * 1024U, &text) != 0) { buf_free(&text); buf_free(&line); buf_printf(out, "read %s: %s", abs, strerror(errno)); return -1; }
    if (text.len && memchr(text.data, '\0', text.len)) { buf_free(&text); buf_free(&line); buf_printf(out, "patch %s: binary file contains embedded NUL", abs); return -1; }
    struct stat st; mode_t mode = (stat(abs, &st) == 0) ? (st.st_mode & 0777) : 0644;
    size_t hunks = 0;
    while (**cursor && strncmp(*cursor, "*** ", 4) != 0) {
        const char *nxt = next_line_buf(*cursor, &line);
        if (!nxt) break;
        *cursor = nxt;
        if (!line.data || strncmp(line.data, "@@", 2) != 0) continue;
        Buf ob, nb; buf_init(&ob); buf_init(&nb);
        while (**cursor && strncmp(*cursor, "@@", 2) && strncmp(*cursor, "*** ", 4)) {
            nxt = next_line_buf(*cursor, &line);
            if (!nxt) break;
            *cursor = nxt;
            const char *ld = line.data ? line.data : "";
            if (ld[0] == ' ') {
                if (ob.len) buf_push_c(&ob, '\n');
                if (nb.len) buf_push_c(&nb, '\n');
                buf_puts(&ob, ld + 1); buf_puts(&nb, ld + 1);
            } else if (ld[0] == '-') {
                if (ob.len) buf_push_c(&ob, '\n');
                buf_puts(&ob, ld + 1);
            } else if (ld[0] == '+') {
                if (nb.len) buf_push_c(&nb, '\n');
                buf_puts(&nb, ld + 1);
            }
        }
        const char *os = ob.data ? ob.data : "", *ns = nb.data ? nb.data : "";
        const char *pos = (os[0] && text.data) ? strstr(text.data, os) : NULL;
        if (os[0] && !pos) {
            buf_free(&ob); buf_free(&nb); buf_free(&text); buf_free(&line);
            buf_printf(out, "patch hunk not found in %s", abs);
            return -1;
        }
        if (pos) {
            Buf nx; buf_init(&nx);
            buf_push(&nx, text.data, (size_t)(pos - text.data));
            buf_puts(&nx, ns); buf_puts(&nx, pos + ob.len);
            buf_free(&text); text = nx; hunks++;
        } else if (ns[0]) { buf_puts(&text, ns); hunks++; }
        buf_free(&ob); buf_free(&nb);
    }
    buf_free(&line);
    if (hunks == 0) {
        buf_free(&text); buf_printf(out, "patch for %s contained no valid @@ hunks", abs); return -1;
    }
    int rc = write_atomic(abs, text.data ? text.data : "", text.len, mode);
    buf_free(&text);
    if (rc != 0) buf_printf(out, "write %s: %s", abs, strerror(errno));
    return rc == 0 ? 0 : -1;
}

int tools_apply_patch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined) {
    const char *p = json_str(args, "patch", NULL);
    if (!p) { buf_puts(out, "apply_patch requires patch"); return -1; }
    Buf summary, line, l2; buf_init(&summary); buf_init(&line); buf_init(&l2);
    char abs[PATH_MAX]; int rc = 0; size_t applied_ops = 0;
    while (rc == 0 && (p = next_line_buf(p, &line)) != NULL) {
        const char *ld = line.data ? line.data : "";
        int kind = !strncmp(ld, "*** Add File: ", 14) ? 1
                 : !strncmp(ld, "*** Delete File: ", 17) ? 2
                 : !strncmp(ld, "*** Update File: ", 17) ? 3 : 0;
        if (!kind) continue;
        const char *raw = ld + (kind == 1 ? 14 : 17);
        const char *desc = kind == 1 ? "creates file" : kind == 2 ? "deletes file" : "patches file";
        if (tools_resolve_and_check(ctx, raw, abs, sizeof(abs), out) != 0 ||
            tools_authorize(ctx, "apply_patch", raw, raw, desc,
                            false, true, false, false, out, out_declined) != 0) {
            rc = -1; break;
        }
        if (kind == 1) {
            Buf c; buf_init(&c);
            while (*p && strncmp(p, "*** ", 4) != 0) {
                p = next_line_buf(p, &l2);
                if (l2.data && l2.data[0] == '+') { buf_puts(&c, l2.data + 1); buf_push_c(&c, '\n'); }
            }
            struct stat st; mode_t mode = (stat(abs, &st) == 0) ? (st.st_mode & 0777) : 0644;
            if (parent_dir_ensure(abs) != 0 || write_atomic(abs, c.data ? c.data : "", c.len, mode) != 0) {
                buf_printf(out, "add %s failed", raw); rc = -1;
            } else { buf_printf(&summary, "Created %s\n", raw); applied_ops++; }
            buf_free(&c);
        } else if (kind == 2) {
            if (unlink(abs) != 0) { buf_printf(out, "delete %s: %s", raw, strerror(errno)); rc = -1; }
            else { buf_printf(&summary, "Deleted %s\n", raw); applied_ops++; }
        } else {
            if (patch_update_file(abs, &p, out) != 0) rc = -1;
            else { buf_printf(&summary, "Updated %s\n", raw); applied_ops++; }
        }
    }
    buf_free(&line); buf_free(&l2);
    if (rc == 0) {
        if (applied_ops == 0) {
            buf_puts(out, "apply_patch applied 0 edits: expected *** Begin Patch format (*** Add File: / *** Update File: / *** Delete File: with @@ hunks)");
            rc = -1;
        } else buf_push(out, summary.data, summary.len);
    }
    buf_free(&summary);
    return rc;
}

typedef int (*walk_file_cb)(const char *abs_p, const char *rel_p, const char *base_name, void *ud);

static void walk_dir_rec(const ToolContext *ctx, const char *dir, const char *rel_prefix,
                         walk_file_cb cb, void *ud, int depth) {
    if (depth >= 64) return;
    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *nm = ent->d_name;
        char full[PATH_MAX], rel[PATH_MAX];
        if (!strcmp(nm, ".") || !strcmp(nm, "..") ||
            !bs_path_join2(full, sizeof(full), dir, nm) ||
            hidden_paths_match(&ctx->hidden, full)) continue;
        if (rel_prefix[0]) { if (!bs_path_join2(rel, sizeof(rel), rel_prefix, nm)) continue; }
        else snprintf(rel, sizeof(rel), "%s", nm);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(nm, ".git") && strcmp(nm, "node_modules") && strcmp(nm, "target") &&
                strcmp(nm, "build") && strcmp(nm, "dist")) {
                walk_dir_rec(ctx, full, rel, cb, ud, depth + 1);
            }
        } else if (S_ISREG(st.st_mode) && cb(full, rel, nm, ud) != 0) {
            break;
        }
    }
    closedir(dp);
}

static bool match_path_glob(const char *pat, const char *rel, const char *base) {
    return glob_match(pat, rel) || (!strchr(pat, '/') && glob_match(pat, base));
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

typedef struct { const char *pat; char *items[GLOB_MAX_HITS]; size_t count; bool truncated; } GlobState;

static int glob_cb(const char *abs_p, const char *rel_p, const char *base_name, void *ud) {
    (void)abs_p;
    GlobState *gs = (GlobState *)ud;
    if (gs->truncated) return 1;
    if (!match_path_glob(gs->pat, rel_p, base_name)) return 0;
    if (gs->count >= GLOB_MAX_HITS) { gs->truncated = true; return 1; }
    gs->items[gs->count++] = bs_strdup(rel_p);
    return 0;
}

int tools_glob(ToolContext *ctx, const Json *args, Buf *out) {
    const char *pat = json_str(args, "pattern", NULL), *raw_p = json_str(args, "path", NULL);
    char base[PATH_MAX];
    if (!pat || !pat[0]) { buf_puts(out, "glob requires pattern"); return -1; }
    if (tools_check_deny(ctx, "glob", raw_p ? raw_p : pat, out) != 0 ||
        tools_resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    GlobState gs = { pat, { 0 }, 0, false };
    walk_dir_rec(ctx, base, "", glob_cb, &gs, 0);
    if (!gs.count) { buf_puts(out, "(no matches)"); return 0; }
    qsort(gs.items, gs.count, sizeof(char *), cmp_str_ptr);
    for (size_t i = 0; i < gs.count; i++) {
        if (i) buf_push_c(out, '\n');
        buf_puts(out, gs.items[i]);
        free(gs.items[i]);
    }
    if (gs.truncated) buf_printf(out, "\n[truncated at %d matches]", GLOB_MAX_HITS);
    return 0;
}

typedef struct {
    const char *pat, *file_glob;
    bool ci, truncated;
    regex_t re;
    size_t limit, hits;
    Buf *out;
} GrepState;

static int grep_file_cb(const char *abs_p, const char *rel_p, const char *base_name, void *ud) {
    GrepState *gs = (GrepState *)ud;
    if (gs->truncated) return 1;
    if (gs->file_glob && gs->file_glob[0] && !match_path_glob(gs->file_glob, rel_p, base_name)) return 0;
    struct stat st;
    if (stat(abs_p, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size > GREP_MAX_FILE) return 0;
    FILE *fp = fopen(abs_p, "rb");
    if (!fp) return 0;
    unsigned char hdr[4096];
    size_t nr = fread(hdr, 1, sizeof(hdr), fp);
    if (nr > 0 && memchr(hdr, '\0', nr) != NULL) { fclose(fp); return 0; }
    rewind(fp);
    char line[4096];
    for (size_t ln = 1; !gs->truncated && fgets(line, sizeof(line), fp); ln++) {
        size_t len = strlen(line);
        bool has_nl = (len > 0 && line[len - 1] == '\n');
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (regexec(&gs->re, line, 0, NULL, 0) == 0) {
            if (gs->hits >= gs->limit) { gs->truncated = true; break; }
            if (gs->out->len) buf_push_c(gs->out, '\n');
            buf_printf(gs->out, "%s:%zu: %s", rel_p, ln, line);
            gs->hits++;
        }
        if (!has_nl) { int ch; while ((ch = fgetc(fp)) != EOF && ch != '\n') {} }
    }
    fclose(fp);
    return gs->truncated ? 1 : 0;
}

int tools_grep(ToolContext *ctx, const Json *args, Buf *out) {
    const char *pat = json_str(args, "pattern", NULL), *raw_p = json_str(args, "path", NULL);
    char base[PATH_MAX];
    if (!pat || !pat[0]) { buf_puts(out, "grep requires pattern"); return -1; }
    if (tools_check_deny(ctx, "grep", raw_p ? raw_p : pat, out) != 0 ||
        tools_resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    GrepState gs;
    memset(&gs, 0, sizeof(gs));
    gs.pat = pat;
    gs.file_glob = json_str(args, "glob", NULL);
    gs.ci = json_bool(args, "case_insensitive", false);
    int64_t lim = json_i64(args, "limit", GREP_MAX_HITS);
    gs.limit = (lim > 0 && lim <= GREP_MAX_HITS) ? (size_t)lim : GREP_MAX_HITS;
    gs.out = out;
    int rerr = regcomp(&gs.re, pat, REG_EXTENDED | REG_NOSUB | (gs.ci ? REG_ICASE : 0));
    if (rerr != 0) {
        char ebuf[256] = "";
        regerror(rerr, &gs.re, ebuf, sizeof(ebuf));
        buf_printf(out, "grep invalid regex '%s': %s", pat, ebuf);
        return -1;
    }
    struct stat st;
    if (stat(base, &st) == 0 && S_ISREG(st.st_mode)) grep_file_cb(base, tools_rel_or_abs(ctx, base), base, &gs);
    else walk_dir_rec(ctx, base, "", grep_file_cb, &gs, 0);
    regfree(&gs.re);
    if (!out->len) buf_puts(out, "(no matches)");
    else if (gs.truncated) buf_printf(out, "\n[truncated at %zu matches]", gs.limit);
    return 0;
}

int tools_list_dir(ToolContext *ctx, const Json *args, Buf *out) {
    const char *raw_p = json_str(args, "path", NULL);
    char base[PATH_MAX];
    if (tools_check_deny(ctx, "list_dir", raw_p ? raw_p : ".", out) != 0 ||
        tools_resolve_and_check(ctx, raw_p, base, sizeof(base), out) != 0) return -1;
    DIR *dp = opendir(base);
    if (!dp) { buf_printf(out, "list_dir %s: %s", base, strerror(errno)); return -1; }
    size_t n = 0, cap = 64;
    char **rows = (char **)malloc(cap * sizeof(char *));
    if (!rows) abort();
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        const char *nm = ent->d_name;
        char full[PATH_MAX];
        if (!strcmp(nm, ".") || !strcmp(nm, "..") ||
            !bs_path_join2(full, sizeof(full), base, nm) ||
            hidden_paths_match(&ctx->hidden, full)) continue;
        struct stat st; bool is_d = (stat(full, &st) == 0 && S_ISDIR(st.st_mode));
        if (n >= cap) { cap *= 2; if (!(rows = (char **)realloc(rows, cap * sizeof(char *)))) abort(); }
        size_t len = strlen(nm); if (!(rows[n] = (char *)malloc(len + 2))) abort();
        memcpy(rows[n], nm, len); rows[n][len] = is_d ? '/' : '\0'; rows[n][len + 1] = '\0'; n++;
    }
    closedir(dp);
    qsort(rows, n, sizeof(char *), cmp_str_ptr);
    for (size_t i = 0; i < n; i++) {
        if (i) buf_push_c(out, '\n');
        buf_puts(out, rows[i]);
        free(rows[i]);
    }
    free(rows);
    return 0;
}
