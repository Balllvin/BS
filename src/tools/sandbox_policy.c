#include "sandbox_int.h"

extern char **environ;

static const char *const HIDDEN_HOME[42] = {
    ".ssh", ".gnupg", ".aws", ".config/gh", ".netrc", ".git-credentials",
    ".docker/config.json", ".kube", ".config/gcloud", ".azure", ".npmrc",
    ".pypirc", ".password-store", ".config/op", ".local/share/keyrings",
    ".dsh/.credentials.yaml", ".dsh/credentials.yaml", ".dsh/sessions",
    ".dsh/storages", ".dsh/.env", ".dsh/.env.disabled-by-bscode",
    ".mozilla", ".config/google-chrome", ".config/chromium",
    ".config/BraveSoftware", ".config/microsoft-edge", ".config/vivaldi",
    ".config/opera", "snap/firefox", "snap/chromium",
    ".var/app/org.mozilla.firefox", ".var/app/com.google.Chrome",
    ".var/app/org.chromium.Chromium", ".var/app/com.brave.Browser",
    "Library/Application Support/Google/Chrome",
    "Library/Application Support/Firefox",
    "Library/Application Support/BraveSoftware",
    "Library/Application Support/Microsoft Edge",
    "Library/Application Support/Chromium",
    "Library/Safari", "Library/Cookies", "Library/Keychains",
};

static const char *const BS_HOME_HIDDEN[13] = {
    "keys.json", "config.json", "logs", "session-titles.json",
    "session-index.json", "cache/session-index.json",
    "peer-sync-state.json", "peer-tokens.json", "peerd-key.pem",
    "sync-backups", "cache/v8", "kv-cache", "kv-cache-splash",
};

static const char *const BS_HARNESS_HIDDEN[7] = {
    ".credentials.yaml", "credentials.yaml", "sessions", "storages",
    "bs.patch.yml", ".env", ".env.disabled-by-bscode",
};

void sb_sa_push(SbStrArr *a, const char *s) {
    if (a->len + 1 >= a->cap) {
        size_t ncap = a->cap ? a->cap * 2 : 32;
        char **np = (char **)realloc(a->items, ncap * sizeof(char *));
        if (!np) abort();
        a->items = np;
        a->cap = ncap;
    }
    a->items[a->len++] = bs_strdup(s);
    a->items[a->len] = NULL;
}

void sb_sa_free(SbStrArr *a) {
    if (!a->items) return;
    for (size_t i = 0; i < a->len; i++) free(a->items[i]);
    free(a->items);
    a->items = NULL;
    a->len = 0;
    a->cap = 0;
}

static void sa_push_norm(SbStrArr *a, const char *p) {
    if (!p || !p[0]) return;
    char norm[PATH_MAX];
    normalize_lexical_path(p, norm, sizeof(norm));
    if (norm[0]) sb_sa_push(a, norm);
}

static void sa_push_join(SbStrArr *a, const char *base, const char *rel) {
    if (!base || !base[0] || !rel || !rel[0]) return;
    char joined[PATH_MAX * 2];
    if (strcmp(base, "/") == 0) snprintf(joined, sizeof(joined), "/%s", rel);
    else snprintf(joined, sizeof(joined), "%s/%s", base, rel);
    sa_push_norm(a, joined);
}

static int cmp_str_ptr(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void sa_sort_dedup(SbStrArr *a) {
    if (a->len == 0) return;
    qsort(a->items, a->len, sizeof(char *), cmp_str_ptr);
    size_t w = 1;
    for (size_t r = 1; r < a->len; r++) {
        if (strcmp(a->items[r], a->items[w - 1]) != 0) a->items[w++] = a->items[r];
        else free(a->items[r]);
    }
    a->len = w;
    a->items[a->len] = NULL;
}

bool sb_is_dotenv_name(const char *name) {
    return strcmp(name, ".env") == 0 || strncmp(name, ".env.", 5) == 0;
}

static bool path_inside(const char *p, const char *dir) {
    if (!p || !dir || !dir[0]) return false;
    if (strcmp(dir, "/") == 0) return p[0] == '/';
    size_t dlen = strlen(dir);
    return strncmp(p, dir, dlen) == 0 && (p[dlen] == '\0' || p[dlen] == '/');
}

static void resolve_abs_norm(const char *p, char *out, size_t cap) {
    if (!p || !p[0]) { out[0] = '\0'; return; }
    if (p[0] == '/') { normalize_lexical_path(p, out, cap); return; }
    char cwdbuf[PATH_MAX];
    if (getcwd(cwdbuf, sizeof(cwdbuf))) {
        char joined[PATH_MAX * 2];
        snprintf(joined, sizeof(joined), "%s/%s", cwdbuf, p);
        normalize_lexical_path(joined, out, cap);
    } else {
        normalize_lexical_path(p, out, cap);
    }
}

void sb_resolve_real_or_norm(const char *p, char *out, size_t cap) {
    char rp[PATH_MAX];
    if (realpath(p, rp)) snprintf(out, cap, "%s", rp);
    else resolve_abs_norm(p, out, cap);
}

static void join_norm_pair(const char *base, const char *tail, char *out, size_t cap) {
    char joined[PATH_MAX * 2 + 2];
    if (!tail || !tail[0]) snprintf(joined, sizeof(joined), "%s", base);
    else if (strcmp(base, "/") == 0) snprintf(joined, sizeof(joined), "/%s", tail);
    else snprintf(joined, sizeof(joined), "%s/%s", base, tail);
    normalize_lexical_path(joined, out, cap);
}

static void resolve_canonical_path(const char *abs_norm, char *out, size_t cap) {
    if (!abs_norm || !abs_norm[0]) { if (cap) out[0] = '\0'; return; }
    char cur[PATH_MAX];
    snprintf(cur, sizeof(cur), "%s", abs_norm);
    for (int hop = 0; hop < 8; hop++) {
        char rp[PATH_MAX];
        if (realpath(cur, rp)) { snprintf(out, cap, "%s", rp); return; }

        struct stat st;
        if (lstat(cur, &st) == 0 && S_ISLNK(st.st_mode)) {
            char target[PATH_MAX];
            ssize_t n = readlink(cur, target, sizeof(target) - 1);
            if (n > 0) {
                target[n] = '\0';
                if (target[0] == '/') {
                    normalize_lexical_path(target, cur, sizeof(cur));
                } else {
                    char dir[PATH_MAX];
                    snprintf(dir, sizeof(dir), "%s", cur);
                    char *sl = strrchr(dir, '/');
                    if (sl == dir) dir[1] = '\0';
                    else if (sl) *sl = '\0';
                    else snprintf(dir, sizeof(dir), "/");
                    join_norm_pair(dir, target, cur, sizeof(cur));
                }
                continue;
            }
        }

        char prefix[PATH_MAX];
        snprintf(prefix, sizeof(prefix), "%s", cur);
        bool followed_link = false;
        for (;;) {
            char *sl = strrchr(prefix, '/');
            if (!sl) break;
            size_t plen = (sl == prefix) ? 1 : (size_t)(sl - prefix);
            const char *tail = cur + plen;
            while (*tail == '/') tail++;
            if (sl == prefix) prefix[1] = '\0';
            else *sl = '\0';

            if (realpath(prefix, rp)) {
                join_norm_pair(rp, tail, out, cap);
                return;
            }
            if (lstat(prefix, &st) == 0 && S_ISLNK(st.st_mode)) {
                char target[PATH_MAX];
                ssize_t n = readlink(prefix, target, sizeof(target) - 1);
                if (n > 0) {
                    target[n] = '\0';
                    char resolved_link[PATH_MAX];
                    if (target[0] == '/') {
                        normalize_lexical_path(target, resolved_link, sizeof(resolved_link));
                    } else {
                        char parent[PATH_MAX];
                        snprintf(parent, sizeof(parent), "%s", prefix);
                        char *psl = strrchr(parent, '/');
                        if (psl == parent) parent[1] = '\0';
                        else if (psl) *psl = '\0';
                        else snprintf(parent, sizeof(parent), "/");
                        join_norm_pair(parent, target, resolved_link, sizeof(resolved_link));
                    }
                    join_norm_pair(resolved_link, tail, cur, sizeof(cur));
                    followed_link = true;
                    break;
                }
            }
            if (strcmp(prefix, "/") == 0) break;
        }
        if (!followed_link) break;
    }
    normalize_lexical_path(cur, out, cap);
}

static void scan_dotenv_dir(const char *dir, const char *proj_lex,
                            const char *proj_real, SbStrArr *sa) {
    if (!dir || !dir[0]) return;
    char d_real[PATH_MAX];
    sb_resolve_real_or_norm(dir, d_real, sizeof(d_real));
    if (proj_lex[0] && (path_inside(dir, proj_lex) || path_inside(d_real, proj_lex))) return;
    if (proj_real[0] && (path_inside(dir, proj_real) || path_inside(d_real, proj_real))) return;

    sa_push_join(sa, dir, ".env");
    if (strcmp(d_real, dir) != 0) sa_push_join(sa, d_real, ".env");

    DIR *dp = opendir(dir);
    if (!dp) return;
    struct dirent *ent;
    while ((ent = readdir(dp)) != NULL) {
        if (sb_is_dotenv_name(ent->d_name)) sa_push_join(sa, dir, ent->d_name);
    }
    closedir(dp);
}

void hidden_paths_build(const char *cwd, HiddenPaths *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    BsPaths bp;
    bs_paths_get(&bp);
    const char *home = bp.home[0] ? bp.home : getenv("HOME");
    char home_norm[PATH_MAX] = { 0 }, home_real[PATH_MAX] = { 0 };
    if (home && home[0]) {
        resolve_abs_norm(home, home_norm, sizeof(home_norm));
        sb_resolve_real_or_norm(home_norm, home_real, sizeof(home_real));
    }

    SbStrArr sa = { 0 };
    if (home_norm[0]) {
        for (size_t i = 0; i < sizeof(HIDDEN_HOME) / sizeof(HIDDEN_HOME[0]); i++) {
            sa_push_join(&sa, home_norm, HIDDEN_HOME[i]);
            if (strcmp(home_real, home_norm) != 0) sa_push_join(&sa, home_real, HIDDEN_HOME[i]);
        }
    }
    if (bp.bs_home[0]) {
        char bh_norm[PATH_MAX], bh_real[PATH_MAX];
        resolve_abs_norm(bp.bs_home, bh_norm, sizeof(bh_norm));
        resolve_canonical_path(bh_norm, bh_real, sizeof(bh_real));
        for (size_t i = 0; i < sizeof(BS_HOME_HIDDEN) / sizeof(BS_HOME_HIDDEN[0]); i++) {
            sa_push_join(&sa, bh_norm, BS_HOME_HIDDEN[i]);
            if (strcmp(bh_real, bh_norm) != 0) sa_push_join(&sa, bh_real, BS_HOME_HIDDEN[i]);
        }
        char harness_norm[PATH_MAX], harness_real[PATH_MAX];
        if (bp.harness_home[0]) resolve_abs_norm(bp.harness_home, harness_norm, sizeof(harness_norm));
        else join_norm_pair(bh_norm, "harness", harness_norm, sizeof(harness_norm));
        resolve_canonical_path(harness_norm, harness_real, sizeof(harness_real));
        for (size_t i = 0; i < sizeof(BS_HARNESS_HIDDEN) / sizeof(BS_HARNESS_HIDDEN[0]); i++) {
            sa_push_join(&sa, harness_norm, BS_HARNESS_HIDDEN[i]);
            if (strcmp(harness_real, harness_norm) != 0) sa_push_join(&sa, harness_real, BS_HARNESS_HIDDEN[i]);
        }
    }

    char proj_lex[PATH_MAX] = { 0 }, proj_real[PATH_MAX] = { 0 };
    if (cwd && cwd[0]) {
        resolve_abs_norm(cwd, proj_lex, sizeof(proj_lex));
        sb_resolve_real_or_norm(proj_lex, proj_real, sizeof(proj_real));
    }
    if (home_norm[0]) scan_dotenv_dir(home_norm, proj_lex, proj_real, &sa);

    if (proj_lex[0]) {
        const char *bases[2] = { proj_lex, proj_real };
        int nb = (strcmp(proj_lex, proj_real) != 0) ? 2 : 1;
        for (int b = 0; b < nb; b++) {
            char cur[PATH_MAX];
            snprintf(cur, sizeof(cur), "%s", bases[b]);
            for (;;) {
                char *sl = strrchr(cur, '/');
                if (!sl) break;
                if (sl == cur) { if (cur[1] == '\0') break; cur[1] = '\0'; }
                else *sl = '\0';
                scan_dotenv_dir(cur, proj_lex, proj_real, &sa);
                if (strcmp(cur, "/") == 0) break;
            }
        }
    }

    sa_sort_dedup(&sa);
    out->paths = sa.items;
    out->n_paths = sa.len;
}

void hidden_paths_free(HiddenPaths *hp) {
    if (!hp) return;
    str_list_free(hp->paths, hp->n_paths);
    hp->paths = NULL;
    hp->n_paths = 0;
}

static bool hp_bsearch(const HiddenPaths *hp, const char *key) {
    if (!hp || !hp->paths || hp->n_paths == 0) return false;
    return bsearch(&key, hp->paths, hp->n_paths, sizeof(char *), cmp_str_ptr) != NULL;
}

static bool hidden_paths_match_one(const HiddenPaths *hp, const char *norm) {
    if (!norm || !norm[0]) return false;
    char probe[PATH_MAX];
    snprintf(probe, sizeof(probe), "%s", norm);
    for (size_t i = 1; probe[i]; i++) {
        if (probe[i] == '/') {
            probe[i] = '\0';
            if (hp_bsearch(hp, probe)) return true;
            probe[i] = '/';
        }
    }
    if (hp_bsearch(hp, probe)) return true;

    const char *sl = strrchr(norm, '/');
    const char *base = sl ? sl + 1 : norm;
    if (sb_is_dotenv_name(base) && strcmp(base, ".env") != 0 && sl) {
        size_t dlen = (size_t)(sl - norm);
        if (dlen == 0) return hp_bsearch(hp, "/.env");
        if (dlen + 5 < sizeof(probe)) {
            memcpy(probe, norm, dlen);
            memcpy(probe + dlen, "/.env", 6);
            return hp_bsearch(hp, probe);
        }
    }
    return false;
}

bool hidden_paths_match(const HiddenPaths *hp, const char *path) {
    if (!hp || !hp->paths || hp->n_paths == 0 || !path || !path[0]) return false;
    char norm[PATH_MAX], canon[PATH_MAX];
    resolve_abs_norm(path, norm, sizeof(norm));
    if (hidden_paths_match_one(hp, norm)) return true;
    resolve_canonical_path(norm, canon, sizeof(canon));
    if (canon[0] && strcmp(canon, norm) != 0 && hidden_paths_match_one(hp, canon)) return true;
    return false;
}

static bool ascii_icontains(const char *hay, const char *needle) {
    size_t nlen = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < nlen && p[i] &&
               toupper((unsigned char)p[i]) == toupper((unsigned char)needle[i])) {
            i++;
        }
        if (i == nlen) return true;
    }
    return false;
}

bool is_sensitive_env_name(const char *name) {
    if (!name) return false;
    return ascii_icontains(name, "KEY") ||
           ascii_icontains(name, "TOKEN") ||
           ascii_icontains(name, "SECRET");
}

char **build_sanitized_env(void) {
    SbStrArr sa = { 0 };
    if (environ) {
        for (size_t i = 0; environ[i]; i++) {
            const char *entry = environ[i];
            const char *eq = strchr(entry, '=');
            size_t klen = eq ? (size_t)(eq - entry) : strlen(entry);
            char *kbuf = (char *)malloc(klen + 1);
            if (!kbuf) abort();
            memcpy(kbuf, entry, klen);
            kbuf[klen] = '\0';
            bool sens = is_sensitive_env_name(kbuf);
            free(kbuf);
            if (!sens) sb_sa_push(&sa, entry);
        }
    }
    if (!sa.items) {
        sa.items = (char **)calloc(1, sizeof(char *));
        if (!sa.items) abort();
    }
    return sa.items;
}

void free_env_list(char **envp) {
    if (!envp) return;
    for (size_t i = 0; envp[i]; i++) free(envp[i]);
    free(envp);
}
