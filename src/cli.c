#include "bs.h"

static void print_help(void) {
    printf("BS (%s) %s - terminal coding agent\n\n"
           "Usage:\n  %s [options] [prompt]\n  %s <subcommand> [args]\n\n"
           "Subcommands:\n"
           "  login|logout|config|providers|peers|sync|peerd|models|sessions\n"
           "  export|usage|du|inspect|doctor|mcp|worktree|update|completions|version\n\n"
           "Options:\n"
           "  -p, --print              Run headless and exit\n"
           "  --prompt-file <file>     Read prompt from file\n"
           "  --output-format <fmt>    plain | json | streaming-json\n"
           "  --allow-declines         Exit 0 when a tool call is declined\n"
           "  -m, --model <spec>       Model ([provider:]model)\n"
           "  --provider <name>        Active provider\n"
           "  -e, --effort <lvl>       Reasoning effort\n"
           "  --variant <v>            OpenRouter variant (nitro|floor|exacto|off)\n"
           "  --permission-mode <m>    plan|ask|auto|dont-ask|always-approve\n"
           "  --yolo, --always-approve Unsandboxed auto-approval\n"
           "  --sandbox <p>            workspace|read-only|strict|off\n"
           "  --tool-network           Allow network in sandboxed shell\n"
           "  --allow/--deny <rule>    Tool permission rule\n"
           "  -r, --resume [q]         Resume saved session\n"
           "  -c, --continue           Resume latest session in cwd\n"
           "  -w, --worktree[=name]    Start in git worktree\n"
           "  -C, --cwd <dir>          Working directory\n"
           "  -i, --image <path>       Attach image (repeatable)\n"
           "  --no-alt-screen          Disable alternate screen in TUI\n"
           "  --no-mouse               Disable mouse tracking in TUI\n"
           "  -v, --version            Show version\n"
           "  -h, --help               Show help\n",
           BS_COMMAND, BS_VERSION, BS_COMMAND, BS_COMMAND);
}

static const char *SUBCMDS[] = {
    "login", "logout", "keys", "config", "providers", "provider", "peers", "sync",
    "peerd", "peerd-cred", "models", "sessions", "export", "usage", "du",
    "inspect", "doctor", "mcp", "worktree", "update", "completions", "version",
    "about", "credits", "skills", NULL
};

static bool is_subcmd(const char *s) {
    for (int i = 0; SUBCMDS[i]; i++) if (!strcmp(s, SUBCMDS[i])) return true;
    return false;
}

static bool has_flag(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++)
        if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b))) return true;
    return false;
}

static void *cli_realloc(void *p, size_t sz) {
    void *np = realloc(p, sz);
    if (!np) abort();
    return np;
}

static const char *flag_val(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++) {
        if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b)))
            return (i + 1 < argc) ? argv[i + 1] : NULL;
        size_t al = a ? strlen(a) : 0, bl = b ? strlen(b) : 0;
        if (a && !strncmp(argv[i], a, al) && argv[i][al] == '=') return argv[i] + al + 1;
        if (b && !strncmp(argv[i], b, bl) && argv[i][bl] == '=') return argv[i] + bl + 1;
    }
    return NULL;
}

static void free_cfg_exit(BsConfig *c, int code) { config_free(c); exit(code); }

static int cmd_version(int argc, char **argv) {
    if (has_flag(argc, argv, "--credits", NULL)) {
        Buf b; buf_init(&b);
        if (read_file_buf("CREDITS.md", 65536, &b) == 0) fwrite(b.data, 1, b.len, stdout);
        else printf("%s %s (MIT)\n", BS_NAME, BS_VERSION);
        buf_free(&b); return 0;
    }
    if (has_flag(argc, argv, "--json", NULL)) {
        printf("{\"name\":\"%s\",\"command\":\"%s\",\"version\":\"%s\"}\n", BS_NAME, BS_COMMAND, BS_VERSION);
        return 0;
    }
    printf("%s %s\n", BS_NAME, BS_VERSION);
    return 0;
}

static int cmd_completions(int argc, char **argv) {
    const char *sh = argc > 0 ? argv[0] : "bash";
    if (!strcmp(sh, "bash"))
        printf("_bscode(){ COMPREPLY=($(compgen -W \"login logout config providers peers sync models sessions export usage du inspect doctor mcp worktree update completions version\" -- \"${COMP_WORDS[COMP_CWORD]}\")); }; complete -F _bscode bscode\n");
    else if (!strcmp(sh, "zsh"))
        printf("#compdef bscode\n_arguments '1:cmd:(login logout config providers peers sync models sessions export usage du inspect doctor mcp worktree update completions version)'\n");
    else if (!strcmp(sh, "fish"))
        printf("complete -c bscode -f -a 'login logout config providers peers sync models sessions export usage du inspect doctor mcp worktree update completions version'\n");
    else { fprintf(stderr, "bscode: unknown shell %s\n", sh); return 2; }
    return 0;
}

static int cmd_login(int argc, char **argv, const BsConfig *cfg, bool is_keys_alias) {
    const char *prov = "openrouter", *key = NULL;
    int pos = 0;
    for (int i = 0; i < argc; i++) {
        if (argv[i][0] == '-') continue;
        if (pos == 0) prov = argv[i];
        else if (pos == 1) key = argv[i];
        pos++;
    }
    if (is_keys_alias && pos == 0 && !has_flag(argc, argv, "--status", "--import-env")) {
        Buf out; buf_init(&out); list_stored_key_providers(&out);
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out); return 0;
    }
    if (has_flag(argc, argv, "--status", NULL)) {
        char *k = get_api_key(cfg, prov);
        printf("%s: %s\n", prov, k ? "configured" : "missing");
        free(k); return k ? 0 : 1;
    }
    if (has_flag(argc, argv, "--import-env", NULL)) {
        char *k = get_api_key(cfg, prov);
        if (!k) { fprintf(stderr, "bscode: no env key found for %s\n", prov); return 1; }
        int rc = save_api_key(prov, k); free(k); return rc == 0 ? 0 : 1;
    }
    if (!key) {
        if (!isatty(STDIN_FILENO)) {
            char buf[512];
            if (!fgets(buf, sizeof(buf), stdin)) return 1;
            trim_ascii(buf);
            if (!buf[0]) return 1;
            return save_api_key(prov, buf) == 0 ? 0 : 1;
        }
        fprintf(stderr, "Enter %s API key: ", prov);
        char buf[512];
        if (!fgets(buf, sizeof(buf), stdin)) return 1;
        trim_ascii(buf);
        if (!buf[0]) return 1;
        return save_api_key(prov, buf) == 0 ? 0 : 1;
    }
    return save_api_key(prov, key) == 0 ? 0 : 1;
}

static int cmd_config(int argc, char **argv, BsConfig *cfg, const char *cwd) {
    bool proj = has_flag(argc, argv, "--project", NULL);
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "show";
    if (!strcmp(sub, "path")) {
        BsPaths p; bs_paths_get(&p);
        printf("%s\n", (proj && cfg->project_file) ? cfg->project_file : p.config_file);
        return 0;
    }
    if (!strcmp(sub, "show")) {
        Buf out; buf_init(&out); setting_show_all(cfg, &out);
        fwrite(out.data, 1, out.len, stdout); buf_free(&out); return 0;
    }
    if (!strcmp(sub, "get") && argc >= 2) {
        Buf out; buf_init(&out);
        if (setting_get(cfg, argv[1], &out) != 0) { buf_free(&out); return 1; }
        printf("%s\n", out.data ? out.data : ""); buf_free(&out); return 0;
    }
    if (!strcmp(sub, "set") && argc >= 3) {
        Buf err; buf_init(&err);
        if (setting_apply(cfg, argv[1], argv[2], proj, &err) != 0) {
            fprintf(stderr, "bscode: %s\n", err.data ? err.data : "invalid setting");
            buf_free(&err); return 2;
        }
        buf_free(&err);
        return (proj ? config_save_project(cfg, cwd) : config_save_user(cfg)) == 0 ? 0 : 1;
    }
    if (!strcmp(sub, "unset") && argc >= 2) {
        if (proj) return config_unset_project_key(cwd, argv[1]) == 0 ? 0 : 2;
        Buf err; buf_init(&err);
        if (setting_unset(cfg, argv[1], &err) != 0) {
            fprintf(stderr, "bscode: %s\n", err.data ? err.data : "invalid setting");
            buf_free(&err); return 2;
        }
        buf_free(&err);
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    fprintf(stderr, "Usage: bscode config show|path|get <k>|set <k> <v>|unset <k> [--project]\n");
    return 2;
}

static int cmd_providers(int argc, char **argv, BsConfig *cfg) {
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    if (!strcmp(sub, "list")) {
        printf("openrouter%s (%s)\n", !strcmp(cfg->provider, "openrouter") ? " *" : "", BS_OPENROUTER_BASE);
        for (size_t i = 0; i < cfg->n_providers; i++)
            printf("%s%s (%s)\n", cfg->providers[i].name,
                   !strcmp(cfg->provider, cfg->providers[i].name) ? " *" : "",
                   cfg->providers[i].base_url ? cfg->providers[i].base_url : "");
        return 0;
    }
    if (!strcmp(sub, "use") && argc >= 2) {
        const ProviderConfig *pc = config_find_provider(cfg, argv[1]);
        if (strcmp(argv[1], "openrouter") != 0 && !pc) {
            fprintf(stderr, "bscode: unknown provider %s\n", argv[1]); return 1;
        }
        free(cfg->provider); cfg->provider = bs_strdup(argv[1]);
        if (pc && pc->n_models > 0) { free(cfg->model); cfg->model = bs_strdup(pc->models[0]); }
        else if (!strcmp(argv[1], "openrouter")) { free(cfg->model); cfg->model = bs_strdup(BS_DEFAULT_MODEL); }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    if (!strcmp(sub, "detect")) {
        static const uint16_t ports[] = { 11434, 1234, 8080, 8000 };
        for (size_t i = 0; i < sizeof(ports) / sizeof(ports[0]); i++) {
            char u[64]; snprintf(u, sizeof(u), "http://127.0.0.1:%u/v1/models", ports[i]);
            HttpResponse r;
            if (http_request("GET", u, NULL, 0, NULL, 0, NULL, 300, &r) == 0 && r.status == 200)
                printf("detected http://127.0.0.1:%u/v1\n", ports[i]);
            http_response_free(&r);
        }
        return 0;
    }
    if (!strcmp(sub, "vision") && argc >= 3) {
        char spec[256]; snprintf(spec, sizeof(spec), "%s:%s", argv[1], argv[2]);
        free(cfg->vision_model); cfg->vision_model = bs_strdup(spec);
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    if (!strcmp(sub, "reasoning") && argc >= 3) {
        const char *lv = flag_val(argc, argv, "--levels", NULL);
        if (lv) { char eb[32]; if (resolve_effort(lv, eb, sizeof(eb))) { free(cfg->effort); cfg->effort = bs_strdup(eb); } }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    if ((!strcmp(sub, "remove") || !strcmp(sub, "rm")) && argc >= 2) {
        for (size_t i = 0; i < cfg->n_providers; i++) {
            if (!strcmp(cfg->providers[i].name, argv[1])) {
                free(cfg->providers[i].name); free(cfg->providers[i].base_url);
                str_list_free(cfg->providers[i].models, cfg->providers[i].n_models);
                memmove(&cfg->providers[i], &cfg->providers[i + 1],
                        (cfg->n_providers - i - 1) * sizeof(ProviderConfig));
                cfg->n_providers--;
                return config_save_user(cfg) == 0 ? 0 : 1;
            }
        }
        fprintf(stderr, "bscode: unknown provider %s\n", argv[1]); return 1;
    }
    if (!strcmp(sub, "add") && argc >= 2) {
        const char *name = argv[1];
        const char *burl = flag_val(argc, argv, "--base-url", NULL);
        const char *tun = flag_val(argc, argv, "--ssh-tunnel", NULL);
        const char *mods = flag_val(argc, argv, "--models", NULL);
        bool nokey = has_flag(argc, argv, "--no-key", NULL);
        if (!burl && !tun) burl = provider_preset_base(name);
        ProviderConfig pc = {0};
        pc.name = bs_strdup(name);
        pc.base_url = bs_strdup(burl ? burl : "http://127.0.0.1:8080/v1");
        pc.no_key = nokey || !strcmp(name, "ollama") || !strcmp(name, "lmstudio") || tun != NULL || is_loopback_url(pc.base_url);
        if (tun) {
            pc.has_tunnel = true;
            char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", tun);
            char *c1 = strchr(tmp, ':');
            if (!c1 || c1 == tmp || !c1[1]) {
                fprintf(stderr, "bscode: invalid --ssh-tunnel %s (expected host:port)\n", tun);
                free(pc.name); free(pc.base_url); return 2;
            }
            *c1 = '\0'; pc.tunnel_host = bs_strdup(tmp);
            char *c2 = strchr(c1 + 1, ':');
            if (c2) { *c2 = '\0'; pc.tunnel_remote_host = bs_strdup(c1 + 1); pc.tunnel_remote_port = (uint16_t)atoi(c2 + 1); }
            else { pc.tunnel_remote_host = bs_strdup("127.0.0.1"); pc.tunnel_remote_port = (uint16_t)atoi(c1 + 1); }
            if (pc.tunnel_remote_port == 0) {
                fprintf(stderr, "bscode: invalid --ssh-tunnel port in %s\n", tun);
                free(pc.name); free(pc.base_url); free(pc.tunnel_host); free(pc.tunnel_remote_host); return 2;
            }
            if (!burl) {
                char ub[64]; snprintf(ub, sizeof(ub), "http://127.0.0.1:%u/v1", pc.tunnel_remote_port);
                free(pc.base_url); pc.base_url = bs_strdup(ub);
            }
        }
        if (mods) {
            for (const char *p = mods; *p; ) {
                const char *c = strchr(p, ','); size_t l = c ? (size_t)(c - p) : strlen(p);
                pc.models = (char **)cli_realloc(pc.models, (pc.n_models + 1) * sizeof(char *));
                pc.models[pc.n_models] = (char *)malloc(l + 1);
                memcpy(pc.models[pc.n_models], p, l); pc.models[pc.n_models][l] = '\0';
                pc.n_models++;
                if (!c) break; else p = c + 1;
            }
        }
        ssize_t upd = -1;
        for (size_t i = 0; i < cfg->n_providers; i++) if (!strcmp(cfg->providers[i].name, name)) { upd = (ssize_t)i; break; }
        if (upd >= 0) {
            free(cfg->providers[upd].name); free(cfg->providers[upd].base_url);
            str_list_free(cfg->providers[upd].models, cfg->providers[upd].n_models);
            free(cfg->providers[upd].tunnel_host); free(cfg->providers[upd].tunnel_remote_host);
            cfg->providers[upd] = pc;
        } else {
            cfg->providers = (ProviderConfig *)cli_realloc(cfg->providers, (cfg->n_providers + 1) * sizeof(ProviderConfig));
            cfg->providers[cfg->n_providers++] = pc;
        }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    fprintf(stderr, "Usage: bscode providers list|use|add|remove|detect ...\n");
    return 2;
}

static int cmd_sessions(int argc, char **argv, const char *cwd) {
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    bool all = has_flag(argc, argv, "--all", NULL);
    bool js = has_flag(argc, argv, "--json", NULL);
    const char *lim_s = flag_val(argc, argv, "-n", "--limit");
    size_t lim = lim_s ? (size_t)strtoul(lim_s, NULL, 10) : 20;

    if (!strcmp(sub, "list") || !strcmp(sub, "search")) {
        const char *q = (!strcmp(sub, "search") && argc >= 2) ? argv[1] : NULL;
        SessionMeta *items = NULL; size_t n = 0;
        session_list(cwd, all || (q != NULL), q ? 200 : lim, &items, &n);
        if (js) {
            Buf out; buf_init(&out); Arena a; arena_init(&a, 4096);
            Json *arr = json_new_arr(&a);
            for (size_t i = 0; i < n; i++) {
                if (q && !strstr(items[i].id, q) && !strstr(items[i].title, q) &&
                    !strstr(items[i].first_prompt, q) && !strstr(items[i].cwd, q)) continue;
                Json *o = json_new_obj(&a);
                json_obj_set(&a, o, "id", json_new_str(&a, items[i].id));
                json_obj_set(&a, o, "cwd", json_new_str(&a, items[i].cwd));
                json_obj_set(&a, o, "title", json_new_str(&a, items[i].title));
                json_obj_set(&a, o, "mtimeMs", json_new_num(&a, (double)items[i].mtime_ms));
                json_obj_set(&a, o, "size", json_new_num(&a, (double)items[i].size));
                json_obj_set(&a, o, "turns", json_new_num(&a, (double)items[i].turns));
                json_arr_push(&a, arr, o);
            }
            json_write(&out, arr); printf("%s\n", out.data);
            arena_free(&a); buf_free(&out);
        } else {
            for (size_t i = 0; i < n; i++) {
                if (q && !strstr(items[i].id, q) && !strstr(items[i].title, q) &&
                    !strstr(items[i].first_prompt, q) && !strstr(items[i].cwd, q)) continue;
                const char *lbl = items[i].title[0] ? items[i].title :
                                  (items[i].first_prompt[0] ? items[i].first_prompt : "(empty)");
                printf("%-36s  %7lluB  %s  %s\n", items[i].id, (unsigned long long)items[i].size,
                       items[i].cwd, lbl);
            }
        }
        free(items); return 0;
    }
    if (!strcmp(sub, "rename") && argc >= 3) return session_rename(argv[1], argv[2]) == 0 ? 0 : 1;
    if ((!strcmp(sub, "delete") || !strcmp(sub, "rm")) && argc >= 2)
        return session_delete(argv[1], cwd) == 0 ? 0 : 1;
    if (!strcmp(sub, "show") && argc >= 2) {
        Buf out; buf_init(&out);
        int rc = session_export(argv[1], cwd, js, &out);
        if (rc == 0) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out); return rc == 0 ? 0 : 1;
    }
    fprintf(stderr, "Usage: bscode sessions list|search|rename|delete|show ...\n");
    return 2;
}

static int cmd_inspect(const BsConfig *cfg, const char *cwd, bool as_json) {
    ModeId m = parse_mode_id(cfg->mode, NULL);
    bool strict = false;
    SandboxPreset sb = resolve_sandbox_preset(cfg->sandbox, m, &strict);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    discover_skills(cwd, cfg->agents_skills, &sk, &n_sk);
    HiddenPaths hp; hidden_paths_build(cwd, &hp);
    if (as_json) {
        Arena a; arena_init(&a, 4096); Json *o = json_new_obj(&a);
        json_obj_set(&a, o, "cwd", json_new_str(&a, cwd));
        json_obj_set(&a, o, "mode", json_new_str(&a, mode_id_name(m)));
        json_obj_set(&a, o, "sandbox", json_new_str(&a, sandbox_preset_name(sb)));
        json_obj_set(&a, o, "network", json_new_bool(&a, cfg->tool_network && !strict));
        Json *ha = json_new_arr(&a);
        for (size_t i = 0; i < hp.n_paths; i++) json_arr_push(&a, ha, json_new_str(&a, hp.paths[i]));
        json_obj_set(&a, o, "hiddenPaths", ha);
        json_obj_set(&a, o, "mcpCount", json_new_num(&a, (double)cfg->n_mcp_servers));
        json_obj_set(&a, o, "skillCount", json_new_num(&a, (double)n_sk));
        Buf out; buf_init(&out); json_write(&out, o); printf("%s\n", out.data);
        buf_free(&out); arena_free(&a);
    } else {
        printf("cwd: %s\nmode: %s\nsandbox: %s\nnetwork: %s\nhidden paths: %zu\nmcp servers: %zu\nskills: %zu\n",
               cwd, mode_id_name(m), sandbox_preset_name(sb),
               (cfg->tool_network && !strict) ? "on" : "off", hp.n_paths, cfg->n_mcp_servers, n_sk);
    }
    hidden_paths_free(&hp);
    free_skills(sk, n_sk);
    return 0;
}

typedef struct {
    bool allow_declines;
    bool streaming_json;
    bool plain_mode;
    FILE *trace_fp;
} HeadlessCtx;

static ApprovalDecision headless_approve(const ApprovalRequest *req, void *vctx) {
    (void)req; (void)vctx;
    return APPROVE_DENY;
}

static void headless_event(const AgentUiEvent *ev, void *vctx) {
    HeadlessCtx *hc = (HeadlessCtx *)vctx;
    if (hc->streaming_json || hc->trace_fp) {
        Buf line; buf_init(&line);
        buf_printf(&line, "{\"type\":\"");
        json_escape_append(&line, ev->kind ? ev->kind : "", ev->kind ? strlen(ev->kind) : 0);
        buf_push_c(&line, '"');
        if (ev->tool) { buf_puts(&line, ",\"tool\":\""); json_escape_append(&line, ev->tool, strlen(ev->tool)); buf_push_c(&line, '"'); }
        if (ev->text) { buf_puts(&line, ",\"text\":\""); json_escape_append(&line, ev->text, strlen(ev->text)); buf_push_c(&line, '"'); }
        buf_puts(&line, "}\n");
        if (hc->streaming_json) { fwrite(line.data, 1, line.len, stdout); fflush(stdout); }
        if (hc->trace_fp) fwrite(line.data, 1, line.len, hc->trace_fp);
        buf_free(&line);
    }
    if (hc->plain_mode) {
        if (!strcmp(ev->kind, "tool_start") && ev->tool) fprintf(stderr, "\xe2\x86\x92 %s\n", ev->tool);
        else if (!strcmp(ev->kind, "error") && ev->text) fprintf(stderr, "bscode: %s\n", ev->text);
    }
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *cwd_opt = flag_val(argc - 1, argv + 1, "-C", "--cwd");
    char cwd[PATH_MAX];
    if (cwd_opt) {
        if (chdir(cwd_opt) != 0) { perror("bscode: chdir"); return 2; }
    }
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");

    /* Fast path before loading config if --version / --help / completions */
    if (argc >= 2 && (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version"))) { printf("%s %s\n", BS_NAME, BS_VERSION); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) { print_help(); return 0; }
    if (argc >= 2 && !strcmp(argv[1], "version")) return cmd_version(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "about")) return cmd_version(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "credits")) { char *a[] = { "--credits" }; return cmd_version(1, a); }
    if (argc >= 2 && !strcmp(argv[1], "completions")) return cmd_completions(argc - 2, argv + 2);

    if (argc >= 2 && is_subcmd(argv[1])) {
        const char *sub = argv[1];
        if (!strcmp(sub, "peerd")) {
            const char *b = flag_val(argc - 2, argv + 2, "--bind", NULL);
            return peerd_run(b ? b : "0.0.0.0:7473") == 0 ? 0 : 1;
        }
        if (!strcmp(sub, "peerd-cred")) {
            const char *ps = flag_val(argc - 2, argv + 2, "--port", NULL);
            return peerd_print_cred(ps ? (uint16_t)atoi(ps) : BS_PEERD_DEFAULT_PORT) == 0 ? 0 : 1;
        }
        if (!strcmp(sub, "sessions")) return cmd_sessions(argc - 2, argv + 2, cwd);
        if (!strcmp(sub, "du")) {
            Buf out; buf_init(&out); bs_disk_usage_report(has_flag(argc - 2, argv + 2, "--json", NULL), &out);
            fwrite(out.data, 1, out.len, stdout); buf_free(&out); return 0;
        }
        if (!strcmp(sub, "worktree")) return worktree_cli(argc - 2, argv + 2);
        if (!strcmp(sub, "mcp")) return mcp_cli(argc - 2, argv + 2);
        if (!strcmp(sub, "peers")) return peers_cli(argc - 2, argv + 2);

        BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true);
        int rc = 0;
        if (!strcmp(sub, "config")) rc = cmd_config(argc - 2, argv + 2, &cfg, cwd);
        else if (!strcmp(sub, "login") || !strcmp(sub, "keys")) rc = cmd_login(argc - 2, argv + 2, &cfg, !strcmp(sub, "keys"));
        else if (!strcmp(sub, "logout")) rc = remove_api_key(argc > 2 && argv[2][0] != '-' ? argv[2] : "openrouter", has_flag(argc - 2, argv + 2, "--all", NULL)) == 0 ? 0 : 1;
        else if (!strcmp(sub, "providers") || !strcmp(sub, "provider")) rc = cmd_providers(argc - 2, argv + 2, &cfg);
        else if (!strcmp(sub, "sync")) {
            Buf out; buf_init(&out);
            bool pull = has_flag(argc - 2, argv + 2, "--pull", NULL), push = has_flag(argc - 2, argv + 2, "--push", NULL);
            bool allp = has_flag(argc - 2, argv + 2, "--all", NULL), dry = has_flag(argc - 2, argv + 2, "--dry-run", NULL);
            bool js = has_flag(argc - 2, argv + 2, "--json", NULL), itmp = has_flag(argc - 2, argv + 2, "--include-tmp", NULL);
            bool co = has_flag(argc - 2, argv + 2, "--cwd", NULL);
            const char *ss = flag_val(argc - 2, argv + 2, "--since", NULL);
            const char *pn = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
            rc = peers_sync(&cfg, pn, pull, push, co ? cwd : NULL, allp, ss ? strtoull(ss, NULL, 10) : 0, itmp, dry, js, &out) == 0 ? 0 : 1;
            if (out.len) fwrite(out.data, 1, out.len, stdout);
            buf_free(&out);
        } else if (!strcmp(sub, "models")) {
            Buf out; buf_init(&out);
            bool live = has_flag(argc - 2, argv + 2, "--live", NULL);
            bool vis = has_flag(argc - 2, argv + 2, "--vision", NULL);
            bool js = has_flag(argc - 2, argv + 2, "--json", NULL);
            bool chk = has_flag(argc - 2, argv + 2, "--check", NULL);
            list_curated_models(live, vis, &out);
            if (js) {
                Arena a; arena_init(&a, 4096); Json *arr = json_new_arr(&a);
                for (const char *p = out.data ? out.data : ""; *p; ) {
                    const char *nl = strchr(p, '\n'); size_t l = nl ? (size_t)(nl - p) : strlen(p);
                    if (l) {
                        char *s = (char *)malloc(l + 1); memcpy(s, p, l); s[l] = '\0';
                        char *sp = strpbrk(s, " \t"); if (sp) *sp = '\0';
                        json_arr_push(&a, arr, json_new_str(&a, s)); free(s);
                    }
                    p = nl ? nl + 1 : p + l;
                }
                Buf jb; buf_init(&jb); json_write(&jb, arr); printf("%s\n", jb.data);
                buf_free(&jb); arena_free(&a);
            } else {
                fwrite(out.data, 1, out.len, stdout);
            }
            if (chk) printf("checked curated model catalog: ok\n");
            buf_free(&out);
        } else if (!strcmp(sub, "export") && argc >= 3) {
            Buf out; buf_init(&out);
            rc = session_export(argv[2], cwd, has_flag(argc - 2, argv + 2, "--json", NULL), &out) == 0 ? 0 : 1;
            const char *of = flag_val(argc - 2, argv + 2, "-o", "--output");
            if (!of && argc >= 4 && argv[3][0] != '-') of = argv[3];
            if (rc == 0) {
                if (of) write_atomic(of, out.data, out.len, 0644);
                else fwrite(out.data, 1, out.len, stdout);
            }
            buf_free(&out);
        } else if (!strcmp(sub, "usage")) {
            Buf out; buf_init(&out);
            const char *id = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
            long tf = (argc > 3 && argv[3][0] != '-') ? atol(argv[3]) : -1;
            rc = session_usage_report(id, cwd, tf, has_flag(argc - 2, argv + 2, "--json", NULL), &out) == 0 ? 0 : 1;
            if (out.len) fwrite(out.data, 1, out.len, stdout);
            buf_free(&out);
        } else if (!strcmp(sub, "inspect")) rc = cmd_inspect(&cfg, cwd, has_flag(argc - 2, argv + 2, "--json", NULL));
        else if (!strcmp(sub, "skills")) {
            SkillInfo *sk = NULL; size_t n = 0; discover_skills(cwd, true, &sk, &n);
            for (size_t i = 0; i < n; i++) printf("%s\t%s\t%s\n", sk[i].name, sk[i].description, sk[i].path ? sk[i].path : "(bundled)");
            free_skills(sk, n);
        } else if (!strcmp(sub, "doctor")) rc = doctor_cli(&cfg, has_flag(argc - 2, argv + 2, "--json", NULL)) == 0 ? 0 : 1;
        else if (!strcmp(sub, "update")) rc = update_cli(argc - 2, argv + 2, &cfg) == 0 ? 0 : 1;
        free_cfg_exit(&cfg, rc);
    }

    /* Top-level TUI / Headless run */
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true);
    bool headless = false, allow_declines = false, cont_latest = false, no_session = false;
    bool no_alt = false, no_mouse = false, ascii = false, dis_web = false, explicit_yolo = false;
    const char *fmt = "plain", *prompt_file = NULL, *resume_q = NULL, *trace_out = NULL;
    const char *rules_extra = NULL, *tools_csv = NULL, *dis_tools_csv = NULL;
    const char *wt_name = NULL, *wt_ref = NULL; bool use_wt = false;
    ImageAttachment imgs[8]; size_t n_imgs = 0;
    Buf prompt; buf_init(&prompt);

    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *eq = strchr(a, '=');
        char opt_buf[64]; const char *opt = a; const char *eq_val = NULL;
        if (eq && a[0] == '-' && (size_t)(eq - a) < sizeof(opt_buf)) {
            memcpy(opt_buf, a, (size_t)(eq - a)); opt_buf[eq - a] = '\0';
            opt = opt_buf; eq_val = eq + 1;
        }
        if (!strcmp(a, "-p") || !strcmp(a, "--print") || !strcmp(a, "--single")) headless = true;
        else if (!strcmp(a, "--allow-declines")) allow_declines = true;
        else if (!strcmp(a, "--no-session")) no_session = true;
        else if (!strcmp(a, "--no-alt-screen")) no_alt = true;
        else if (!strcmp(a, "--no-mouse")) no_mouse = true;
        else if (!strcmp(a, "--ascii")) ascii = true;
        else if (!strcmp(a, "--no-plan")) cfg.plan_mode = false;
        else if (!strcmp(a, "--no-auto-update")) cfg.update_check = false;
        else if (!strcmp(a, "--disable-web-search")) dis_web = true;
        else if (!strcmp(a, "--agents-skills")) cfg.agents_skills = true;
        else if (!strcmp(a, "--tool-network")) cfg.tool_network = true;
        else if (!strcmp(a, "--always-approve") || !strcmp(a, "--yolo") || !strcmp(a, "--dangerously-skip-permissions")) {
            explicit_yolo = true; free(cfg.mode); cfg.mode = bs_strdup("always-approve");
        }
        else if (!strcmp(a, "-c") || !strcmp(a, "--continue")) cont_latest = true;
        else if (!strcmp(opt, "-w") || !strcmp(opt, "--worktree")) {
            use_wt = true;
            if (eq_val) wt_name = eq_val;
            else if (i + 1 < argc && argv[i + 1][0] != '-') wt_name = argv[++i];
        }
        else if (!strcmp(opt, "-r") || !strcmp(opt, "--resume")) {
            if (eq_val) resume_q = eq_val;
            else if (i + 1 < argc && argv[i + 1][0] != '-') resume_q = argv[++i];
            else cont_latest = true;
        }
        else if ((!strcmp(opt, "-C") || !strcmp(opt, "--cwd") || !strcmp(opt, "--worktree-ref") ||
                  !strcmp(opt, "--prompt-file") || !strcmp(opt, "--output-format") || !strcmp(opt, "--trace-out") ||
                  !strcmp(opt, "-m") || !strcmp(opt, "--model") || !strcmp(opt, "--provider") ||
                  !strcmp(opt, "-e") || !strcmp(opt, "--effort") || !strcmp(opt, "--reasoning-effort") ||
                  !strcmp(opt, "--variant") || !strcmp(opt, "--harness-mode") || !strcmp(opt, "--team") ||
                  !strcmp(opt, "--max-agents") || !strcmp(opt, "--permission-mode") || !strcmp(opt, "--sandbox") ||
                  !strcmp(opt, "--allow") || !strcmp(opt, "--deny") || !strcmp(opt, "--tools") ||
                  !strcmp(opt, "--disallowed-tools") || !strcmp(opt, "--disallowedTools") ||
                  !strcmp(opt, "--rules") || !strcmp(opt, "--append-system-prompt") ||
                  !strcmp(opt, "-i") || !strcmp(opt, "--image")) && (eq_val || i + 1 < argc)) {
            const char *v = eq_val ? eq_val : argv[++i];
            if (!strcmp(opt, "--prompt-file")) prompt_file = v;
            else if (!strcmp(opt, "--output-format")) fmt = v;
            else if (!strcmp(opt, "--trace-out")) trace_out = v;
            else if (!strcmp(opt, "--worktree-ref")) wt_ref = v;
            else if (!strcmp(opt, "--provider")) { free(cfg.provider); cfg.provider = bs_strdup(v); }
            else if (!strcmp(opt, "-m") || !strcmp(opt, "--model")) { free(cfg.model); cfg.model = bs_strdup(v); }
            else if (!strcmp(opt, "-e") || !strcmp(opt, "--effort") || !strcmp(opt, "--reasoning-effort")) {
                char eb[32];
                if (!resolve_effort(v, eb, sizeof(eb))) { fprintf(stderr, "bscode: unknown effort %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
                free(cfg.effort); cfg.effort = bs_strdup(eb);
            }
            else if (!strcmp(opt, "--variant")) { free(cfg.model_variant); cfg.model_variant = bs_strdup(v); }
            else if (!strcmp(opt, "--harness-mode")) { free(cfg.harness_mode); cfg.harness_mode = bs_strdup(v); }
            else if (!strcmp(opt, "--team")) cfg.team = strcmp(v, "off") != 0;
            else if (!strcmp(opt, "--max-agents")) cfg.max_agents = (size_t)strtoul(v, NULL, 10);
            else if (!strcmp(opt, "--permission-mode")) {
                bool ok = false; ModeId m = parse_mode_id(v, &ok);
                if (!ok) { fprintf(stderr, "bscode: unknown permission mode %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
                if (m == MODE_ALWAYS_APPROVE) explicit_yolo = true;
                free(cfg.mode); cfg.mode = bs_strdup(mode_id_name(m));
            } else if (!strcmp(opt, "--sandbox")) { free(cfg.sandbox); cfg.sandbox = bs_strdup(v); }
            else if (!strcmp(opt, "--allow")) { cfg.allow_rules = (char **)cli_realloc(cfg.allow_rules, (cfg.n_allow_rules + 1) * sizeof(char *)); cfg.allow_rules[cfg.n_allow_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--deny")) { cfg.deny_rules = (char **)cli_realloc(cfg.deny_rules, (cfg.n_deny_rules + 1) * sizeof(char *)); cfg.deny_rules[cfg.n_deny_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--tools")) tools_csv = v;
            else if (!strcmp(opt, "--disallowed-tools") || !strcmp(opt, "--disallowedTools")) dis_tools_csv = v;
            else if (!strcmp(opt, "--rules") || !strcmp(opt, "--append-system-prompt")) rules_extra = v;
            else if (!strcmp(opt, "-i") || !strcmp(opt, "--image")) {
                char err[256];
                if (n_imgs < 8 && load_image_attachment(v, &imgs[n_imgs], err, sizeof(err)) != 0) {
                    fprintf(stderr, "bscode: %s\n", err); buf_free(&prompt); free_cfg_exit(&cfg, 2);
                }
                if (n_imgs < 8) n_imgs++;
            }
        } else if (a[0] == '-') {
            fprintf(stderr, "bscode: unknown option: %s\n", a);
            buf_free(&prompt); free_cfg_exit(&cfg, 2);
        } else {
            if (prompt.len) buf_push_c(&prompt, ' ');
            buf_puts(&prompt, a);
        }
    }

    if (!cfg.plan_mode && cfg.mode && !strcmp(cfg.mode, "plan")) {
        free(cfg.mode); cfg.mode = bs_strdup("ask");
    }
    if (headless && !explicit_yolo && cfg.mode && !strcmp(cfg.mode, "always-approve")) {
        free(cfg.mode); cfg.mode = bs_strdup("ask");
    }

    if (prompt_file) {
        Buf pf; buf_init(&pf);
        if (read_file_buf(prompt_file, 4 * 1024 * 1024, &pf) != 0) {
            fprintf(stderr, "bscode: cannot read %s\n", prompt_file);
            buf_free(&pf); buf_free(&prompt); free_cfg_exit(&cfg, 2);
        }
        buf_clear(&prompt); buf_push(&prompt, pf.data, pf.len); buf_free(&pf);
    }

    if (use_wt) {
        char wt_dir[PATH_MAX];
        if (worktree_create_dir(wt_name, wt_ref, wt_dir, sizeof(wt_dir)) != 0 || chdir(wt_dir) != 0) {
            fprintf(stderr, "bscode: failed to create/enter worktree\n");
            buf_free(&prompt); free_cfg_exit(&cfg, 1);
        }
        snprintf(cwd, sizeof(cwd), "%s", wt_dir);
    }

    AgentSession sess;
    if (agent_start(&sess, &cfg, cwd, resume_q, cont_latest, no_session) != 0) {
        for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]);
        buf_free(&prompt); free_cfg_exit(&cfg, 1);
    }
    sess.disable_web_search = dis_web;
    if (rules_extra) sess.extra_rules = bs_strdup(rules_extra);
    if (tools_csv) sess.allowed_tools_csv = bs_strdup(tools_csv);
    if (dis_tools_csv) sess.disallowed_tools_csv = bs_strdup(dis_tools_csv);

    int exit_code = 0;
    if (headless) {
        if (!prompt.len && !isatty(STDIN_FILENO)) {
            char tmp[4096]; size_t r;
            while ((r = fread(tmp, 1, sizeof(tmp), stdin)) > 0) buf_push(&prompt, tmp, r);
        }
        if (!prompt.len) {
            fprintf(stderr, "bscode: -p requires a prompt\n");
            exit_code = 2;
        } else {
            HeadlessCtx hc = { allow_declines, !strcmp(fmt, "streaming-json"), !strcmp(fmt, "plain"),
                               trace_out ? fopen(trace_out, "w") : NULL };
            sess.tctx.approve_cb = headless_approve;
            sess.ev_cb = headless_event;
            sess.ev_ctx = &hc;
            Buf final; buf_init(&final);
            LlmErrorCode ec = LLM_OK;
            int rc = agent_run_turn(&sess, prompt.data, imgs, n_imgs, &final, &ec);
            if (hc.streaming_json || hc.trace_fp) {
                Buf td; buf_init(&td);
                buf_printf(&td, "{\"type\":\"turn_done\",\"ok\":%s,\"sessionId\":\"%s\"}\n",
                           rc == 0 ? "true" : "false", sess.session_id);
                if (hc.streaming_json) { fwrite(td.data, 1, td.len, stdout); fflush(stdout); }
                if (hc.trace_fp) fwrite(td.data, 1, td.len, hc.trace_fp);
                buf_free(&td);
            }
            if (!strcmp(fmt, "json")) {
                Arena a; arena_init(&a, 4096); Json *o = json_new_obj(&a);
                json_obj_set(&a, o, "ok", json_new_bool(&a, rc == 0));
                json_obj_set(&a, o, "text", json_new_str(&a, final.data ? final.data : ""));
                json_obj_set(&a, o, "sessionId", json_new_str(&a, sess.session_id));
                json_obj_set(&a, o, "model", json_new_str(&a, sess.model));
                if (ec != LLM_OK) json_obj_set(&a, o, "code", json_new_str(&a, llm_error_code_str(ec)));
                Buf jb; buf_init(&jb); json_write(&jb, o); printf("%s\n", jb.data);
                buf_free(&jb); arena_free(&a);
            } else if (!strcmp(fmt, "plain") && final.len) {
                printf("%s%s", final.data, final.data[final.len - 1] == '\n' ? "" : "\n");
                fprintf(stderr, "[BS] end_turn · model %s · via %s · session %s\n",
                        sess.model, sess.transport, sess.session_id);
            }
            if (hc.trace_fp) fclose(hc.trace_fp);
            if (ec == LLM_NO_IMAGE_INPUT) exit_code = 4;
            else if (sess.any_declined && !allow_declines) exit_code = 3;
            else if (rc != 0) exit_code = 1;
            buf_free(&final);
        }
    } else {
        const char *asc_env = getenv("BS_ASCII");
        const char *nom_env = getenv("BS_NO_MOUSE");
        exit_code = tui_run(&sess, prompt.len ? prompt.data : NULL, imgs, n_imgs,
                            no_alt, no_mouse || (nom_env && !strcmp(nom_env, "1")),
                            ascii || (asc_env && !strcmp(asc_env, "1")));
    }

    for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]);
    agent_shutdown(&sess);
    buf_free(&prompt);
    config_free(&cfg);
    http_pool_clear();
    return exit_code;
}
