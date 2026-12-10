#include "guard_int.h"

const char *guard_path_base(const char *w) {
    const char *sl = strrchr(w, '/');
    return sl ? sl + 1 : w;
}

bool guard_has_dyn(const char *s) {
    return s && strstr(s, GUARD_DYN_MARK) != NULL;
}

bool guard_is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

bool guard_is_word_ch(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

bool guard_in_strv(const char *s, const char *const *v) {
    for (; v && *v; v++) if (strcmp(s, *v) == 0) return true;
    return false;
}

bool guard_in_words(const char *s, const char *words) {
    if (!s || !s[0] || !words || strchr(s, ' ')) return false;
    size_t len = strlen(s);
    for (const char *p = words; *p;) {
        const char *sp = strchr(p, ' ');
        size_t wlen = sp ? (size_t)(sp - p) : strlen(p);
        if (wlen == len && memcmp(p, s, len) == 0) return true;
        if (!sp) break;
        p = sp + 1;
    }
    return false;
}

const char *guard_first_arg_words(char *const *args, size_t n, const char *words) {
    for (size_t i = 0; i < n; i++) if (guard_in_words(args[i], words)) return args[i];
    return NULL;
}

bool guard_any_arg_prefix(char *const *args, size_t n, const char *pfx) {
    size_t plen = strlen(pfx);
    for (size_t i = 0; i < n; i++) if (strncmp(args[i], pfx, plen) == 0) return true;
    return false;
}

bool guard_has_short_flag(char *const *args, size_t n, char ch) {
    for (size_t i = 0; i < n; i++) {
        if (args[i][0] == '-' && isalpha((unsigned char)args[i][1]) && strchr(args[i] + 1, ch)) return true;
    }
    return false;
}

bool guard_is_assign(const char *s, bool shell_ok) {
    if (!guard_is_ident_start(s[0])) return false;
    size_t i = 1;
    while (guard_is_word_ch(s[i])) i++;
    if (shell_ok && s[i] == '[') {
        const char *rb = strchr(s + i + 1, ']');
        if (!rb) return false;
        i = (size_t)(rb - s) + 1;
    }
    if (shell_ok && s[i] == '+') i++;
    return s[i] == '=';
}

bool guard_is_valued_eq_opt(const char *s) {
    if (s[0] != '-') return false;
    size_t i = (s[1] == '-') ? 2 : 1;
    if (!isalpha((unsigned char)s[i])) return false;
    while (guard_is_word_ch(s[i]) || s[i] == '-') i++;
    return s[i] == '=';
}

bool guard_is_alpha_c_opt(const char *s, bool last_only) {
    size_t len = strlen(s);
    if (len < 2 || s[0] != '-' || s[1] == '-' || (last_only && s[len - 1] != 'c')) return false;
    bool has_c = false;
    for (size_t i = 1; s[i]; i++) {
        if (!isalpha((unsigned char)s[i])) return false;
        if (s[i] == 'c') has_c = true;
    }
    return has_c;
}

bool guard_is_mkfs_cmd(const char *s) {
    if (strcmp(s, "mkfs") == 0) return true;
    if (strncmp(s, "mkfs.", 5) != 0 || !s[5]) return false;
    for (size_t i = 5; s[i]; i++) if (!guard_is_word_ch(s[i])) return false;
    return true;
}

bool guard_is_rsync_remote(const char *s) {
    if (strncmp(s, "rsync://", 8) == 0) return true;
    if (!s[0] || strchr("/.~-", s[0])) return false;
    for (size_t i = 1; s[i]; i++) {
        if (s[i] == '/') return false;
        if (s[i] == ':') return true;
    }
    return false;
}

static bool tool_name_matches(const char *rule_name_lower, const char *tool_lower) {
    static const struct { const char *canon, *aliases; } tbl[] = {
        { "bash", "bash shell run_command exec" },
        { "read", "read read_file view cat" },
        { "write", "write write_file create create_file" },
        { "edit", "edit apply_patch str_replace multi_edit edit_file multiedit patch" },
        { "webfetch", "web_fetch fetch webfetch" },
        { "websearch", "web_search websearch" },
        { "grep", "grep search" },
        { "glob", "glob find_files ls list" },
    };
    for (size_t i = 0; i < sizeof(tbl) / sizeof(tbl[0]); i++) {
        if (strcmp(rule_name_lower, tbl[i].canon) == 0) {
            return guard_in_words(tool_lower, tbl[i].aliases);
        }
    }
    return strcmp(rule_name_lower, tool_lower) == 0;
}

static bool shell_spec_matches(const char *spec, const char *c) {
    size_t slen = strlen(spec);
    if (slen >= 2 && strcmp(spec + slen - 2, ":*") == 0) {
        size_t plen = slen - 2;
        return (strlen(c) == plen && strncmp(c, spec, plen) == 0) ||
               (strncmp(c, spec, plen) == 0 && c[plen] == ' ');
    }
    return strchr(spec, '*') ? glob_match(spec, c) : (strcmp(c, spec) == 0);
}

static void collect_all_commands(const char *cmd, int depth, StrVec *cmds) {
    LexResult lx;
    guard_lex_script(cmd, &lx);
    for (size_t i = 0; i < lx.n_cmds; i++) {
        char *joined = guard_join_words_replace_dyn(lx.cmds[i].words.items, lx.cmds[i].words.len, NULL);
        guard_sv_push(cmds, joined);
        free(joined);
    }
    if (depth < 8) {
        for (size_t i = 0; i < lx.inner.len; i++) collect_all_commands(lx.inner.items[i], depth + 1, cmds);
    }
    guard_lex_result_free(&lx);
}

static void resolve_against_cwd(const char *cwd, const char *p, char *out, size_t cap) {
    size_t i = 0;
    while (isalpha((unsigned char)p[i])) i++;
    if (i > 0 && strncmp(p + i, "://", 3) == 0) { snprintf(out, cap, "%s", p); return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char joined[PATH_MAX * 2];
    snprintf(joined, sizeof(joined), "%s/%s", (cwd && cwd[0]) ? cwd : "/", p);
    normalize_lexical_path(joined, out, cap);
}

static bool path_spec_matches(const char *spec, const char *arg, const char *cwd) {
    if ((!arg || !arg[0]) && spec[0]) return false;
    char abs_arg[PATH_MAX], pat[PATH_MAX];
    resolve_against_cwd(cwd, arg ? arg : "", abs_arg, sizeof(abs_arg));
    resolve_against_cwd(cwd, (strncmp(spec, "./", 2) == 0) ? spec + 2 : spec, pat, sizeof(pat));
    if (glob_match(pat, abs_arg) || strcmp(abs_arg, pat) == 0) return true;
    size_t plen = strlen(pat);
    size_t dlen = (plen >= 3 && strcmp(pat + plen - 3, "/**") == 0) ? plen - 3 : plen;
    return dlen > 0 && strncmp(abs_arg, pat, dlen) == 0 && abs_arg[dlen] == '/';
}

static bool matches_tool_rule_impl(const char *rule, const char *tool, const char *arg,
                                   const char *cwd, bool recurse_shell) {
    if (!rule || !tool) return false;
    while (isspace((unsigned char)*rule)) rule++;
    if (!guard_is_ident_start(*rule)) return false;

    const char *p = rule;
    while (guard_is_word_ch(*p) || *p == '-') p++;
    size_t nlen = (size_t)(p - rule), tlen = strlen(tool);
    char rule_name[128], tool_lower[128];
    if (nlen >= sizeof(rule_name) || tlen >= sizeof(tool_lower)) return false;
    for (size_t i = 0; i < nlen; i++) rule_name[i] = (char)tolower((unsigned char)rule[i]);
    rule_name[nlen] = '\0';
    for (size_t i = 0; i <= tlen; i++) tool_lower[i] = (char)tolower((unsigned char)tool[i]);
    if (!tool_name_matches(rule_name, tool_lower)) return false;

    while (isspace((unsigned char)*p)) p++;
    if (*p == '\0') return true;
    if (*p++ != '(') return false;
    const char *end = rule + strlen(rule);
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (end <= p || end[-1] != ')') return false;
    for (end--; p < end && isspace((unsigned char)*p); p++) {}
    while (end > p && isspace((unsigned char)end[-1])) end--;
    if (p == end || (end - p == 1 && *p == '*')) return true;

    size_t slen = (size_t)(end - p);
    char *spec = (char *)malloc(slen + 1);
    if (!spec) abort();
    memcpy(spec, p, slen);
    spec[slen] = '\0';

    bool ok = false;
    if (strcmp(rule_name, "bash") == 0) {
        char *cmd = bs_strdup(arg ? arg : "");
        trim_ascii(cmd);
        if (!(ok = shell_spec_matches(spec, cmd)) && recurse_shell) {
            StrVec cmds = { 0 };
            collect_all_commands(cmd, 0, &cmds);
            for (size_t i = 0; i < cmds.len && !ok; i++) ok = shell_spec_matches(spec, cmds.items[i]);
            guard_sv_free(&cmds);
        }
        free(cmd);
    } else {
        ok = path_spec_matches(spec, arg, cwd);
    }
    free(spec);
    return ok;
}

bool matches_tool_rule(const char *rule, const char *tool, const char *arg, const char *cwd) {
    return matches_tool_rule_impl(rule, tool, arg, cwd, true);
}

bool match_rule_list(char *const *rules, size_t n_rules, const char *tool,
                     const char *arg, const char *cwd) {
    if (!rules || n_rules == 0) return false;
    for (size_t i = 0; i < n_rules; i++) {
        if (rules[i] && matches_tool_rule(rules[i], tool, arg, cwd)) return true;
    }
    return false;
}

bool match_allow_rule_list(char *const *rules, size_t n_rules, const char *tool,
                           const char *arg, const char *cwd) {
    if (!rules || n_rules == 0 || !tool) return false;
    char tl[128];
    size_t tlen = strlen(tool);
    if (tlen >= sizeof(tl)) return false;
    for (size_t i = 0; i <= tlen; i++) tl[i] = (char)tolower((unsigned char)tool[i]);
    if (!tool_name_matches("bash", tl)) return match_rule_list(rules, n_rules, tool, arg, cwd);

    char *cmd = bs_strdup(arg ? arg : "");
    trim_ascii(cmd);
    StrVec cmds = { 0 };
    collect_all_commands(cmd, 0, &cmds);
    free(cmd);
    if (cmds.len == 0) {
        guard_sv_free(&cmds);
        return match_rule_list(rules, n_rules, tool, arg, cwd);
    }
    bool all_ok = true;
    for (size_t i = 0; i < cmds.len && all_ok; i++) {
        bool one_ok = false;
        for (size_t r = 0; r < n_rules && !one_ok; r++) {
            if (rules[r] && matches_tool_rule_impl(rules[r], tool, cmds.items[i], cwd, false)) {
                one_ok = true;
            }
        }
        if (!one_ok) all_ok = false;
    }
    guard_sv_free(&cmds);
    return all_ok;
}

static bool has_tok(const char *hay, const char *tok, bool ci, bool start_wb, bool end_wb) {
    size_t tlen = strlen(tok), hlen = strlen(hay);
    if (tlen == 0 || hlen < tlen) return false;
    for (size_t i = 0; i + tlen <= hlen; i++) {
        bool eq = ci ? (strncasecmp(hay + i, tok, tlen) == 0) : (memcmp(hay + i, tok, tlen) == 0);
        if (eq && !(start_wb && i > 0 && guard_is_word_ch(hay[i - 1])) &&
            !(end_wb && i + tlen < hlen && guard_is_word_ch(hay[i + tlen]))) return true;
    }
    return false;
}

static bool has_any_tok(const char *hay, const char *const *toks, bool ci, bool swb, bool ewb) {
    for (size_t i = 0; toks[i]; i++) if (has_tok(hay, toks[i], ci, swb, ewb)) return true;
    return false;
}

bool guard_code_has_delete(const char *s) {
    static const char *const CODE_DEL[] = {
        "rmtree", "os.remove", "os.unlink", "os.rmdir", "removedirs", "unlinkSync", "rmSync",
        "rmdirSync", "fs.rm", "fs.unlink", "promises.rm", "rimraf", "FileUtils.rm",
        "File.delete", "Remove-Item", "shutil.move", NULL
    };
    return has_any_tok(s, CODE_DEL, false, true, true) ||
           has_tok(s, ".unlink(", false, false, false) ||
           has_tok(s, "truncate(", false, true, false);
}

bool guard_code_has_spawn(const char *s) {
    static const char *const CODE_SPAWN[] = {
        "os.system", "subprocess", "popen", "Popen", "child_process", "execSync", "spawnSync",
        "Bun.spawn", "Deno.Command", "IO.popen", "Open3", "shell_exec", "passthru",
        "proc_open", "do shell script", "Start-Process", "Invoke-Expression", NULL
    };
    static const char *const CALLS[] = { "exec(", "spawn(", "system(", NULL };
    if (has_any_tok(s, CODE_SPAWN, false, true, true) ||
        has_any_tok(s, CALLS, false, true, false)) return true;
    const char *bt1 = strchr(s, '`');
    return bt1 && strchr(bt1 + 1, '`') != NULL;
}

bool guard_code_has_net(const char *s) {
    static const char *const CODE_NET[] = {
        "urllib", "requests.", "http.client", "httpx", "aiohttp", "socket.", "fetch(",
        "http.get", "http.request", "https.get", "https.request", "net.connect",
        "XMLHttpRequest", "Net::HTTP", "open-uri", "LWP::", "IO::Socket", "curl_",
        "Invoke-WebRequest", "Invoke-RestMethod", "websocket", NULL
    };
    if (has_any_tok(s, CODE_NET, true, true, false)) return true;
    const char *fgc = strstr(s, "file_get_contents(");
    return fgc && (has_tok(fgc, "http://", true, false, false) ||
                   has_tok(fgc, "https://", true, false, false));
}

bool guard_has_fork_bomb(const char *src) {
    size_t n = strlen(src);
    for (size_t i = 0; i < n; i++) {
        if (src[i] == '\'' || src[i] == '"') {
            for (char q = src[i++]; i < n && src[i] != q; i++) if (src[i] == '\\' && q == '"') i++;
            continue;
        }
        if (src[i] == '(' && i + 1 < n && src[i + 1] == ')' && i > 0) {
            size_t s = i, j = i + 2;
            while (s > 0 && (guard_is_word_ch(src[s - 1]) || src[s - 1] == ':' || src[s - 1] == '.')) s--;
            size_t flen = i - s, k = 0, depth = 1, hits = 0;
            while (flen > 0 && j < n && (src[j] == ' ' || src[j] == '\t')) j++;
            if (flen == 0 || j >= n || src[j] != '{') continue;
            for (k = j + 1; k < n && depth > 0; k++) depth += (src[k] == '{') - (src[k] == '}');
            bool has_pipe_bg = false;
            for (size_t p = j + 1; p + flen <= k; p++) {
                if (src[p] == '|' || src[p] == '&') has_pipe_bg = true;
                if (memcmp(src + p, src + s, flen) == 0) hits++;
            }
            if (hits >= 2 && has_pipe_bg) return true;
        }
    }
    return false;
}
