#include "bs_agent.h"

static void flag_set(AnalysisState *st, int prio, int mask, const char *fmt, ...) {
    if (mask & 1) st->out->is_destructive = true;
    if (mask & 2) st->out->needs_approval = true;
    if (mask & 4) st->out->needs_network = true;
    if (prio <= st->reason_prio) return;
    st->reason_prio = prio;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(st->out->reason, sizeof(st->out->reason), fmt, ap);
    va_end(ap);
}

#define flag_destructive(st, ...) flag_set((st), 4, 3, __VA_ARGS__)
#define flag_approval(st, p, ...) flag_set((st), (p), 2, __VA_ARGS__)
#define flag_network(st, ...)     flag_set((st), 1, 4, __VA_ARGS__)

typedef struct {
    const char *name, *valued;
    int positional;
    bool privileged, join_as_script, su;
} WrapperSpec;

static const WrapperSpec WRAPPERS[] = {
    { "sudo", "-u -g -C -D -h -p -r -t -U -T --user --group --chdir --prompt --host "
              "--role --type --other-user --close-from --command-timeout", 0, true, false, false },
    { "doas", "-u -C", 0, true, false, false },
    { "pkexec", "--user", 0, true, false, false },
    { "run0", "-u --user -g --group --chdir -D", 0, true, false, false },
    { "command", NULL, 0, false, false, false },
    { "builtin", NULL, 0, false, false, false },
    { "nohup", NULL, 0, false, false, false },
    { "setsid", NULL, 0, false, false, false },
    { "unbuffer", NULL, 0, false, false, false },
    { "chronic", NULL, 0, false, false, false },
    { "exec", "-a", 0, false, false, false },
    { "time", "-f -o --format --output", 0, false, false, false },
    { "nice", "-n --adjustment", 0, false, false, false },
    { "ionice", "-c -n -p -P -u --class --classdata", 0, false, false, false },
    { "stdbuf", "-i -o -e", 0, false, false, false },
    { "caffeinate", "-t -w", 0, false, false, false },
    { "chroot", "--userspec --groups", 1, true, false, false },
    { "timeout", "-k -s --kill-after --signal", 1, false, false, false },
    { "flock", "-w -E --timeout --conflict-exit-code", 1, false, false, false },
    { "xargs", "-I -i -n -P -L -l -d -E -e -s -a --max-args --max-procs "
               "--max-lines --delimiter --arg-file --replace --eof --max-chars", 0, false, false, false },
    { "strace", "-o -e -p -s -u", 0, false, false, false },
    { "ltrace", "-o -e -p -s -u", 0, false, false, false },
    { "watch", "-n -d --interval", 0, false, true, false },
    { "sg", NULL, 1, false, true, false },
    { "su", "-c -s -g -G --command --shell", 0, true, false, true },
};

static size_t git_skip_global(char *const *args, size_t n) {
    size_t j = 0;
    while (j < n) {
        if (guard_in_words(args[j], "-C -c --git-dir --work-tree --namespace --exec-path")) j += 2;
        else if (args[j][0] == '-') j++;
        else break;
    }
    return j < n ? j : n;
}

static void analyze_destructive(const char *name, char *const *w, size_t nw, AnalysisState *st) {
    static const char *const DESTRUCTIVE_CMDS[] = {
        "rm", "rmdir", "unlink", "shred", "wipefs", "srm", "blkdiscard", NULL
    };
    static const char *const GIT_DESTRUCTIVE[] = { "filter-branch", "filter-repo", "rm", NULL };
    char *const *args = w + 1;
    size_t n = nw > 0 ? nw - 1 : 0;

    if (guard_in_strv(name, DESTRUCTIVE_CMDS) || guard_is_mkfs_cmd(name)) flag_destructive(st, "%s deletes data", name);
    if (strcmp(name, "dd") == 0 && guard_any_arg_prefix(args, n, "of=")) flag_destructive(st, "dd writes over a file or device");
    if (strcmp(name, "truncate") == 0) flag_destructive(st, "truncate rewrites a file");
    if (guard_in_words(name, "chmod chown chgrp")) {
        if (guard_has_short_flag(args, n, 'R') || guard_first_arg_words(args, n, "--recursive")) flag_destructive(st, "%s -R changes a whole tree", name);
        const char *m = strcmp(name, "chmod") == 0 ? guard_first_arg_words(args, n, "777 0777 a+rwx") : NULL;
        if (m) flag_destructive(st, "chmod %s opens permissions", m);
    }
    if (guard_in_words(name, "kill pkill killall")) {
        if (guard_first_arg_words(args, n, "-9 -KILL -SIGKILL")) flag_destructive(st, "%s -9 terminates processes", name);
        else flag_approval(st, 3, "%s signals processes", name);
    }
    if (strcmp(name, "mv") == 0 && n >= 2 && guard_in_words(args[n - 1], "/ ~ /*")) flag_destructive(st, "mv into / or ~");
    if (strcmp(name, "rsync") == 0 && (guard_any_arg_prefix(args, n, "--delete") || guard_first_arg_words(args, n, "--remove-source-files"))) flag_destructive(st, "rsync --delete");
    if (strcmp(name, "crontab") == 0 && guard_has_short_flag(args, n, 'r')) flag_destructive(st, "crontab -r");
    if (strcmp(name, "git") != 0) return;

    size_t gi = git_skip_global(args, n); if (gi >= n) return;
    const char *sub = args[gi]; char *const *rest = args + gi + 1; size_t nr = n - gi - 1;
    bool gf = guard_has_short_flag(rest, nr, 'f') || guard_first_arg_words(rest, nr, "--force");

    if (strcmp(sub, "reset") == 0 && guard_first_arg_words(rest, nr, "--hard")) flag_destructive(st, "git reset --hard");
    else if (strcmp(sub, "clean") == 0 && gf) flag_destructive(st, "git clean -f");
    else if (strcmp(sub, "push") == 0) {
        bool push_del = false;
        for (size_t i = 0; i < nr; i++) if (rest[i][0] == ':' && rest[i][1]) push_del = true;
        if (push_del || gf || guard_has_short_flag(rest, nr, 'd') || guard_first_arg_words(rest, nr, "--mirror --delete") || guard_any_arg_prefix(rest, nr, "--force-with-lease") || guard_any_arg_prefix(rest, nr, "+"))
            flag_destructive(st, "git push --force/--delete");
    }
    else if (strcmp(sub, "checkout") == 0 && guard_first_arg_words(rest, nr, "-- . -f --force")) flag_destructive(st, "git checkout discards changes");
    else if (strcmp(sub, "restore") == 0) flag_destructive(st, "git restore discards changes");
    else if (strcmp(sub, "switch") == 0 && (gf || guard_first_arg_words(rest, nr, "--discard-changes"))) flag_destructive(st, "git switch --discard-changes");
    else if (strcmp(sub, "branch") == 0 && (gf || guard_has_short_flag(rest, nr, 'D') || (guard_has_short_flag(rest, nr, 'd') && guard_has_short_flag(rest, nr, 'f')))) flag_destructive(st, "git branch -D");
    else if (strcmp(sub, "stash") == 0 && nr > 0 && guard_in_words(rest[0], "drop clear")) flag_destructive(st, "git stash %s", rest[0]);
    else if (guard_in_strv(sub, GIT_DESTRUCTIVE)) flag_destructive(st, "git %s", sub);
    else if (strcmp(sub, "update-ref") == 0 && guard_has_short_flag(rest, nr, 'd')) flag_destructive(st, "git update-ref -d");
    else if (strcmp(sub, "reflog") == 0 && nr > 0 && guard_in_words(rest[0], "expire delete")) flag_destructive(st, "git reflog %s", rest[0]);
    else if (strcmp(sub, "gc") == 0 && guard_any_arg_prefix(rest, nr, "--prune")) flag_destructive(st, "git gc --prune");
}

static bool pkg_has_subcommand(const char *name, const char *sub) {
    static const char *const GIT_NET[] = {
        "clone", "fetch", "pull", "push", "ls-remote", "submodule", "remote", "archive", NULL
    };
    static const struct { const char *name, *subs; } PKG_MGRS[] = {
        { "npm", "install i add ci update up upgrade publish exec x login adduser view info outdated audit dlx create init" },
        { "pnpm", "install i add update up publish dlx fetch create outdated audit" },
        { "yarn", "install add up upgrade publish dlx create outdated audit npm" },
        { "bun", "install i add update publish x create outdated upgrade" },
        { "pip", "install download index search" },    { "pip3", "install download index search" },
        { "uv", "add sync lock pip run tool python" }, { "poetry", "install add update lock publish" },
        { "pipx", "install run upgrade" },             { "cargo", "install fetch update publish search add" },
        { "go", "get install mod" },                   { "gem", "install update push fetch" },
        { "bundle", "install update" },                { "composer", "install update require" },
        { "apt", "install update upgrade download full-upgrade" },
        { "apt-get", "install update upgrade download dist-upgrade source" },
        { "brew", "install update upgrade fetch tap reinstall" },
        { "dnf", "install update upgrade download" },  { "yum", "install update upgrade" },
        { "pacman", "-S -Sy -Syu -Su" },               { "apk", "add update upgrade fetch" },
        { "snap", "install refresh" },                 { "flatpak", "install update" },
        { "docker", "pull push login search build" },  { "podman", "pull push login search build" },
        { "hg", "clone pull push" },                   { "svn", "checkout co update up commit" },
    };
    if (strcmp(name, "git") == 0) return sub ? guard_in_strv(sub, GIT_NET) : true;
    for (size_t i = 0; i < sizeof(PKG_MGRS) / sizeof(PKG_MGRS[0]); i++) {
        if (strcmp(PKG_MGRS[i].name, name) == 0) return sub ? guard_in_words(sub, PKG_MGRS[i].subs) : true;
    }
    return false;
}

static bool git_is_local_form(const char *sub, char *const *rest, size_t n) {
    const char *op = NULL;
    for (size_t i = 0; i < n; i++) if (rest[i][0] != '-') { op = rest[i]; break; }
    if (strcmp(sub, "remote") == 0) {
        if (op && (strcmp(op, "update") == 0 || strcmp(op, "prune") == 0)) return false;
        if (op && strcmp(op, "show") == 0) return guard_first_arg_words(rest, n, "-n") != NULL;
        return !(op && strcmp(op, "set-head") == 0 && guard_first_arg_words(rest, n, "-a --auto"));
    }
    if (strcmp(sub, "submodule") == 0) return !op || !guard_in_words(op, "update add sync");
    return strcmp(sub, "archive") == 0 && !guard_any_arg_prefix(rest, n, "--remote");
}

static void analyze_network(const char *name, char *const *w, size_t nw, AnalysisState *st) {
    static const char *const NET_CMDS[] = {
        "curl", "wget", "wget2", "fetch", "nc", "ncat", "netcat", "socat", "telnet", "ssh", "scp",
        "sftp", "ftp", "lftp", "aria2c", "http", "https", "httpie", "xh", "dig", "nslookup", "host",
        "ping", "ping6", "traceroute", "mtr", "whois", "gh", "aws", "gcloud", "gsutil", "az",
        "kubectl", "helm", "terraform", "npx", "pnpx", "bunx", "yt-dlp", "openssl", NULL
    };
    if (guard_in_strv(name, NET_CMDS)) { flag_network(st, "%s", name); return; }
    if (strcmp(name, "rsync") == 0) {
        for (size_t i = 1; i < nw; i++) {
            if (guard_is_rsync_remote(w[i])) { flag_network(st, "rsync to a remote host"); return; }
        }
    }
    if (!pkg_has_subcommand(name, NULL)) return;
    char *const *rest = w + 1;
    size_t nr = nw > 0 ? nw - 1 : 0;
    const char *sub = NULL;
    if (strcmp(name, "git") == 0) {
        size_t gi = git_skip_global(rest, nr);
        if (gi < nr) {
            sub = rest[gi];
            if (git_is_local_form(sub, rest + gi + 1, nr - gi - 1)) return;
        }
    } else if (strcmp(name, "pacman") == 0) {
        for (size_t i = 0; i < nr; i++) if (strncmp(rest[i], "-S", 2) == 0) { sub = rest[i]; break; }
    } else {
        for (size_t i = 0; i < nr; i++) {
            if (rest[i][0] != '-' &&
                !(i > 0 && guard_in_words(rest[i - 1], "--prefix -C --dir --cwd"))) {
                sub = rest[i];
                break;
            }
        }
    }
    if (sub && pkg_has_subcommand(name, sub)) flag_network(st, "%s %s", name, sub);
    else if (strcmp(name, "yarn") == 0 && !sub) flag_network(st, "yarn install");
}

static void analyze_interpreter(const char *name, const char *fam, char *const *w,
                                size_t nw, const LexCmd *cmd, AnalysisState *st) {
    static const struct { const char *fam, *flags, *att, *valued; bool py; } tbl[] = {
        { "python", "-c", "-c", "-W -X -m --check-hash-based-pycs", true },
        { "node", "-e --eval -p --print", "-e", "-r --require --import --loader --experimental-loader --conditions -C --env-file --title --max-old-space-size", false },
        { "deno", "eval", NULL, "-c --config --import-map --lock --reload", false },
        { "bun", "-e --eval", "-e", "-r --preload --conditions --env-file -c --config --cwd", false },
        { "perl", "-e -E", "-e", "-I -x", false },
        { "ruby", "-e -E", "-e", "-r -I -C -E --encoding -F -K", false },
        { "lua", "-e", "-e", "-l", false },
        { "osascript", "-e", NULL, "-l -s", false },
        { "php", "-r", "-r", "-c -d -f -z", false },
        { "pwsh", "-c -Command", NULL, "-ExecutionPolicy -ep -WorkingDirectory -wd -InputFormat -OutputFormat", false },
        { "powershell", "-c -Command", NULL, "-ExecutionPolicy -ep -WorkingDirectory -wd -InputFormat -OutputFormat", false },
    };
    const char *inline_code = NULL;
    bool has_file = false;
    for (size_t si = 0; si < sizeof(tbl) / sizeof(tbl[0]); si++) {
        if (strcmp(tbl[si].fam, fam) != 0) continue;
        for (size_t j = 1; j < nw; j++) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { if (j + 1 < nw) has_file = true; break; }
            if (strcmp(a, "-") == 0) { has_file = true; break; }
            if (guard_in_words(a, tbl[si].flags) || (tbl[si].py && guard_is_alpha_c_opt(a, true))) {
                inline_code = (j + 1 < nw) ? w[j + 1] : "";
                break;
            }
            if ((strcmp(fam, "node") == 0 || strcmp(fam, "bun") == 0) &&
                (strncmp(a, "--eval=", 7) == 0 || strncmp(a, "--print=", 8) == 0)) {
                inline_code = strchr(a, '=') + 1;
                break;
            }
            if ((tbl[si].att && strncmp(a, tbl[si].att, 2) == 0 && a[2]) ||
                (strcmp(fam, "perl") == 0 && strncmp(a, "-E", 2) == 0 && a[2])) {
                inline_code = a + 2;
                break;
            }
            if (a[0] != '-') { has_file = true; break; }
            if (tbl[si].valued && guard_in_words(a, tbl[si].valued) && j + 1 < nw) j++;
        }
        break;
    }

    size_t nhd = cmd ? cmd->heredocs.len : 0, nhs = cmd ? cmd->herestrings.len : 0;
    if (!inline_code && nhd == 0 && nhs == 0) {
        if (cmd && cmd->piped_into && !has_file) flag_approval(st, 2, "pipes a script into %s", name);
        return;
    }
    for (size_t bi = 0; bi < (inline_code ? 1 : 0) + nhd + nhs; bi++) {
        size_t idx = bi - (inline_code ? 1 : 0);
        const char *b = (inline_code && bi == 0) ? inline_code
                      : (idx < nhd ? cmd->heredocs.items[idx] : cmd->herestrings.items[idx - nhd]);
        if (guard_has_dyn(b)) flag_approval(st, 2, "%s runs code only known at run time", name);
        if (guard_code_has_delete(b)) flag_destructive(st, "%s code deletes files", name);
        if (guard_code_has_spawn(b)) flag_approval(st, 2, "%s code starts other programs", name);
        if (guard_code_has_net(b)) flag_network(st, "%s code uses the network", name);
    }
}

static void analyze_script(const char *src, AnalysisState *st, int depth);

static void analyze_dyn_str(const char *s, AnalysisState *st, int depth) {
    char *tmp[1] = { (char *)s };
    char *safe = guard_join_words_replace_dyn(tmp, 1, "x");
    analyze_script(safe, st, depth + 1);
    free(safe);
}

static void analyze_simple(char *const *words, size_t n_words, const LexCmd *cmd,
                           AnalysisState *st, int depth) {
    static const char *const KEYWORDS[] = {
        "!", "{", "}", "if", "then", "elif", "else", "fi", "while", "until",
        "do", "done", "case", "esac", "function", "select", "coproc", NULL
    };
    static const char *const SHELLS[] = {
        "bash", "sh", "zsh", "dash", "ksh", "ash", "mksh", "busybox", "fish", NULL
    };
    static const char *const INTERPRETERS[] = {
        "python", "python2", "python3", "node", "nodejs", "deno", "bun",
        "perl", "ruby", "php", "lua", "osascript", "pwsh", "powershell", NULL
    };

    size_t start = 0;
    while (start < n_words && (guard_is_assign(words[start], true) || guard_in_strv(words[start], KEYWORDS))) {
        start++;
    }
    if (start >= n_words) return;
    char *const *w = words + start;
    size_t nw = n_words - start;
    if (strcmp(w[0], "for") == 0 || strcmp(w[0], "in") == 0) return;
    if (guard_has_dyn(w[0])) { flag_approval(st, 2, "command name is computed at run time"); return; }
    const char *name = guard_path_base(w[0]);

    if (strcmp(name, "env") == 0) {
        size_t j = 1;
        for (; j < nw;) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { j++; break; }
            const char *head = guard_in_words(a, "-S --split-string") ? ""
                             : (strncmp(a, "--split-string=", 15) == 0) ? a + 15
                             : (strncmp(a, "-S", 2) == 0 && a[2]) ? a + 2 : NULL;
            if (head) {
                char *tail = guard_join_words_replace_dyn(w + j + 1, nw - j - 1, NULL);
                Buf b; buf_init(&b);
                buf_printf(&b, "%s%s%s", head, (head[0] && tail[0]) ? " " : "", tail);
                analyze_script(b.data ? b.data : "", st, depth + 1);
                buf_free(&b); free(tail);
                return;
            }
            if (guard_in_words(a, "-u -C --unset --chdir")) j += 2;
            else if (a[0] == '-' || guard_is_assign(a, false)) j++;
            else break;
        }
        if (j < nw) analyze_simple(w + j, nw - j, cmd, st, depth + 1);
        return;
    }

    const WrapperSpec *wrap = NULL;
    for (size_t i = 0; i < sizeof(WRAPPERS) / sizeof(WRAPPERS[0]); i++) {
        if (strcmp(WRAPPERS[i].name, name) == 0) { wrap = &WRAPPERS[i]; break; }
    }
    if (wrap) {
        if (wrap->privileged) flag_approval(st, 3, "runs as another user (%s)", name);
        size_t j = 1;
        for (int pos = wrap->positional; j < nw;) {
            const char *a = w[j];
            if (strcmp(a, "--") == 0) { j++; break; }
            if (wrap->su && (guard_in_words(a, "-c --command") || strncmp(a, "--command=", 10) == 0 ||
                             (strncmp(a, "-c", 2) == 0 && a[2]) || guard_is_alpha_c_opt(a, true))) {
                const char *sc = (strncmp(a, "--command=", 10) == 0) ? a + 10
                               : (strncmp(a, "-c", 2) == 0 && a[2]) ? a + 2
                               : (j + 1 < nw) ? w[j + 1] : "";
                analyze_script(sc, st, depth + 1);
                return;
            }
            if (wrap->valued && guard_in_words(a, wrap->valued)) { j += 2; continue; }
            if (guard_is_valued_eq_opt(a)) { j++; continue; }
            if (a[0] == '-' && a[1]) {
                size_t alen = strlen(a);
                char so[3] = { '-', a[alen - 1], '\0' };
                j += (a[1] != '-' && alen > 2 && wrap->valued && guard_in_words(so, wrap->valued)) ? 2 : 1;
            } else if (pos > 0) { pos--; j++; }
            else break;
        }
        if (wrap->su || j >= nw) return;
        if (wrap->join_as_script) {
            char *joined = guard_join_words_replace_dyn(w + j, nw - j, NULL);
            analyze_script(joined, st, depth + 1);
            free(joined);
        } else {
            analyze_simple(w + j, nw - j, cmd, st, depth + 1);
        }
        return;
    }

    if (strcmp(name, "eval") == 0) {
        char *raw = guard_join_words_replace_dyn(w + 1, nw - 1, NULL);
        if (guard_has_dyn(raw)) flag_approval(st, 2, "eval of text only known at run time");
        free(raw);
        char *safe = guard_join_words_replace_dyn(w + 1, nw - 1, "x");
        analyze_script(safe, st, depth + 1);
        free(safe);
        return;
    }

    if (guard_in_strv(name, SHELLS)) {
        if (strcmp(name, "busybox") == 0) {
            if (nw > 1) analyze_simple(w + 1, nw - 1, cmd, st, depth + 1);
            return;
        }
        size_t j = 1;
        const char *inline_s = NULL;
        while (j < nw) {
            const char *a = w[j];
            if (strcmp(a, "-c") == 0 || guard_is_alpha_c_opt(a, false)) {
                inline_s = (j + 1 < nw) ? w[j + 1] : "";
                break;
            }
            if (guard_in_words(a, "-o +o --rcfile --init-file")) j += 2;
            else if (a[0] == '-' || a[0] == '+') j++;
            else break;
        }
        if (inline_s) {
            if (guard_has_dyn(inline_s)) flag_approval(st, 2, "%s -c runs text only known at run time", name);
            analyze_dyn_str(inline_s, st, depth);
            return;
        }
        bool has_file = (j < nw), piped = cmd && cmd->piped_into;
        size_t nhd = cmd ? cmd->heredocs.len : 0, nhs = cmd ? cmd->herestrings.len : 0;
        for (size_t k = 0; k < nhd; k++) analyze_script(cmd->heredocs.items[k], st, depth + 1);
        for (size_t k = 0; k < nhs; k++) {
            const char *hs = cmd->herestrings.items[k];
            if (guard_has_dyn(hs)) flag_approval(st, 2, "%s reads text only known at run time", name);
            analyze_dyn_str(hs, st, depth);
        }
        if (!has_file && nhd == 0 && nhs == 0) {
            if (piped) flag_approval(st, 2, "pipes a script into %s", name);
            else if (cmd && cmd->redirects.len > 0) flag_approval(st, 2, "%s reads a script from a file redirect", name);
        }
        return;
    }

    char fam[64];
    snprintf(fam, sizeof(fam), "%s", name);
    for (size_t fl = strlen(fam); fl > 0 && (isdigit((unsigned char)fam[fl - 1]) || fam[fl - 1] == '.');) {
        fam[--fl] = '\0';
    }
    if (guard_in_strv(fam, INTERPRETERS) || guard_in_strv(name, INTERPRETERS)) {
        analyze_interpreter(name, fam, w, nw, cmd, st);
        return;
    }

    if (strcmp(name, "find") == 0) {
        for (size_t j = 1; j < nw; j++) {
            if (strcmp(w[j], "-delete") == 0) flag_destructive(st, "find -delete");
            if (guard_in_words(w[j], "-exec -execdir -ok -okdir")) {
                StrVec iv = { 0 };
                size_t k = j + 1;
                for (; k < nw && strcmp(w[k], ";") != 0 && strcmp(w[k], "+") != 0; k++) {
                    guard_sv_push(&iv, strcmp(w[k], "{}") == 0 ? "FILE" : w[k]);
                }
                if (iv.len > 0) analyze_simple(iv.items, iv.len, cmd, st, depth + 1);
                guard_sv_free(&iv);
                j = k;
            }
        }
        return;
    }

    analyze_destructive(name, w, nw, st);
    analyze_network(name, w, nw, st);
}

static void analyze_script(const char *src, AnalysisState *st, int depth) {
    static const char *const RAW_DEVS[] = {
        "/dev/sd", "/dev/nvme", "/dev/disk", "/dev/hd",
        "/dev/vd", "/dev/xvd", "/dev/mmcblk", "/dev/rdisk", NULL
    };
    if (depth > GUARD_MAX_DEPTH) { flag_approval(st, 2, "nesting is too deep to read"); return; }
    if (guard_has_fork_bomb(src)) flag_destructive(st, "fork bomb");
    LexResult lx;
    guard_lex_script(src, &lx);
    for (size_t i = 0; i < lx.unknowns.len; i++) flag_approval(st, 2, "%s", lx.unknowns.items[i]);
    for (size_t i = 0; i < lx.inner.len; i++) analyze_script(lx.inner.items[i], st, depth + 1);
    for (size_t i = 0; i < lx.n_cmds; i++) {
        LexCmd *c = &lx.cmds[i];
        for (size_t r = 0; r < c->redirects.len; r++) {
            for (size_t d = 0; RAW_DEVS[d]; d++) {
                if (strncmp(c->redirects.items[r], RAW_DEVS[d], strlen(RAW_DEVS[d])) == 0) {
                    flag_destructive(st, "writes to a raw device (%s)", c->redirects.items[r]);
                    break;
                }
            }
        }
        analyze_simple(c->words.items, c->words.len, c, st, depth);
    }
    guard_lex_result_free(&lx);
}

void shell_analyze(const char *cmd, ShellAnalysis *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!cmd) return;
    for (const char *p = cmd; *p; p++) {
        if (!isspace((unsigned char)*p)) {
            AnalysisState st = { out, 0 };
            analyze_script(cmd, &st, 0);
            return;
        }
    }
}
