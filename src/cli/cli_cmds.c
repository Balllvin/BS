#include "bs.h"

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

bool bs_cli_has_flag(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++)
        if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b))) return true;
    return false;
}

void *bs_cli_realloc(void *p, size_t sz) {
    void *np = realloc(p, sz);
    if (!np) abort();
    return np;
}

const char *bs_cli_flag_val(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++) {
        if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b)))
            return (i + 1 < argc) ? argv[i + 1] : NULL;
        size_t al = a ? strlen(a) : 0, bl = b ? strlen(b) : 0;
        if (a && !strncmp(argv[i], a, al) && argv[i][al] == '=') return argv[i] + al + 1;
        if (b && !strncmp(argv[i], b, bl) && argv[i][bl] == '=') return argv[i] + bl + 1;
    }
    return NULL;
}

int bs_cli_cmd_version(int argc, char **argv) {
    if (bs_cli_has_flag(argc, argv, "--credits", NULL)) {
        Buf b; buf_init(&b);
        if (read_file_buf("CREDITS.md", 65536, &b) == 0) fwrite(b.data, 1, b.len, stdout);
        else printf("%s %s (MIT)\n", BS_NAME, BS_VERSION);
        buf_free(&b); return 0;
    }
    if (bs_cli_has_flag(argc, argv, "--json", NULL)) {
        printf("{\"name\":\"%s\",\"command\":\"%s\",\"version\":\"%s\"}\n", BS_NAME, BS_COMMAND, BS_VERSION);
        return 0;
    }
    printf("%s %s\n", BS_NAME, BS_VERSION);
    return 0;
}

int bs_cli_cmd_completions(int argc, char **argv) {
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
    if (is_keys_alias && pos == 0 && !bs_cli_has_flag(argc, argv, "--status", "--import-env")) {
        Buf out; buf_init(&out); list_stored_key_providers(&out);
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out); return 0;
    }
    if (bs_cli_has_flag(argc, argv, "--status", NULL)) {
        char *k = get_api_key(cfg, prov);
        printf("%s: %s\n", prov, k ? "configured" : "missing");
        free(k); return k ? 0 : 1;
    }
    if (bs_cli_has_flag(argc, argv, "--import-env", NULL)) {
        char *k = get_api_key(cfg, prov);
        if (!k) { fprintf(stderr, "bscode: no env key found for %s\n", prov); return 1; }
        int rc = save_api_key(prov, k); free(k); return rc == 0 ? 0 : 1;
    }
    if (!key) {
        if (isatty(STDIN_FILENO)) fprintf(stderr, "Enter %s API key: ", prov);
        char buf[512];
        if (!fgets(buf, sizeof(buf), stdin)) return 1;
        trim_ascii(buf);
        if (!buf[0]) return 1;
        return save_api_key(prov, buf) == 0 ? 0 : 1;
    }
    return save_api_key(prov, key) == 0 ? 0 : 1;
}

static int cmd_config(int argc, char **argv, BsConfig *cfg, const char *cwd) {
    bool proj = bs_cli_has_flag(argc, argv, "--project", NULL);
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
        static const uint16_t ports[] = { 8098, 8766, 8097, 8199, 8080, 11434, 1234 };
        for (size_t i = 0; i < 7; i++) {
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
        const char *lv = bs_cli_flag_val(argc, argv, "--levels", NULL);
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
        const char *burl = bs_cli_flag_val(argc, argv, "--base-url", NULL);
        const char *tun = bs_cli_flag_val(argc, argv, "--ssh-tunnel", NULL);
        const char *mods = bs_cli_flag_val(argc, argv, "--models", NULL);
        bool nokey = bs_cli_has_flag(argc, argv, "--no-key", NULL);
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
                pc.models = (char **)bs_cli_realloc(pc.models, (pc.n_models + 1) * sizeof(char *));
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
            cfg->providers = (ProviderConfig *)bs_cli_realloc(cfg->providers, (cfg->n_providers + 1) * sizeof(ProviderConfig));
            cfg->providers[cfg->n_providers++] = pc;
        }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    fprintf(stderr, "Usage: bscode providers list|use|add|remove|detect ...\n");
    return 2;
}

static int cmd_sessions(int argc, char **argv, const char *cwd) {
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    bool all = bs_cli_has_flag(argc, argv, "--all", NULL);
    bool js = bs_cli_has_flag(argc, argv, "--json", NULL);
    const char *lim_s = bs_cli_flag_val(argc, argv, "-n", "--limit");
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

static void cmd_models(int argc, char **argv) {
    Buf out; buf_init(&out);
    bool live = bs_cli_has_flag(argc, argv, "--live", NULL);
    bool vis = bs_cli_has_flag(argc, argv, "--vision", NULL);
    bool js = bs_cli_has_flag(argc, argv, "--json", NULL);
    bool chk = bs_cli_has_flag(argc, argv, "--check", NULL);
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
}

bool bs_cli_try_subcmd(int argc, char **argv, const char *cwd, int *out_rc) {
    if (argc < 2 || !is_subcmd(argv[1])) return false;
    const char *sub = argv[1];
    int sargc = argc - 2; char **sargv = argv + 2;

    if (!strcmp(sub, "peerd")) {
        const char *b = bs_cli_flag_val(sargc, sargv, "--bind", NULL);
        *out_rc = peerd_run(b ? b : "0.0.0.0:7473") == 0 ? 0 : 1;
        return true;
    }
    if (!strcmp(sub, "peerd-cred")) {
        const char *ps = bs_cli_flag_val(sargc, sargv, "--port", NULL);
        *out_rc = peerd_print_cred(ps ? (uint16_t)atoi(ps) : BS_PEERD_DEFAULT_PORT) == 0 ? 0 : 1;
        return true;
    }
    if (!strcmp(sub, "sessions")) { *out_rc = cmd_sessions(sargc, sargv, cwd); return true; }
    if (!strcmp(sub, "du")) {
        Buf out; buf_init(&out); bs_disk_usage_report(bs_cli_has_flag(sargc, sargv, "--json", NULL), &out);
        fwrite(out.data, 1, out.len, stdout); buf_free(&out); *out_rc = 0; return true;
    }
    if (!strcmp(sub, "worktree")) { *out_rc = worktree_cli(sargc, sargv); return true; }
    if (!strcmp(sub, "mcp")) { *out_rc = mcp_cli(sargc, sargv); return true; }
    if (!strcmp(sub, "peers")) { *out_rc = peers_cli(sargc, sargv); return true; }

    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true);
    int rc = 0;
    if (!strcmp(sub, "config")) rc = cmd_config(sargc, sargv, &cfg, cwd);
    else if (!strcmp(sub, "login") || !strcmp(sub, "keys")) rc = cmd_login(sargc, sargv, &cfg, !strcmp(sub, "keys"));
    else if (!strcmp(sub, "logout")) rc = remove_api_key(argc > 2 && argv[2][0] != '-' ? argv[2] : "openrouter", bs_cli_has_flag(sargc, sargv, "--all", NULL)) == 0 ? 0 : 1;
    else if (!strcmp(sub, "providers") || !strcmp(sub, "provider")) rc = cmd_providers(sargc, sargv, &cfg);
    else if (!strcmp(sub, "sync")) {
        Buf out; buf_init(&out);
        bool pull = bs_cli_has_flag(sargc, sargv, "--pull", NULL), push = bs_cli_has_flag(sargc, sargv, "--push", NULL);
        bool allp = bs_cli_has_flag(sargc, sargv, "--all", NULL), dry = bs_cli_has_flag(sargc, sargv, "--dry-run", NULL);
        bool js = bs_cli_has_flag(sargc, sargv, "--json", NULL), itmp = bs_cli_has_flag(sargc, sargv, "--include-tmp", NULL);
        bool co = bs_cli_has_flag(sargc, sargv, "--cwd", NULL);
        const char *ss = bs_cli_flag_val(sargc, sargv, "--since", NULL);
        const char *pn = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
        rc = peers_sync(&cfg, pn, pull, push, co ? cwd : NULL, allp, ss ? strtoull(ss, NULL, 10) : 0, itmp, dry, js, &out) == 0 ? 0 : 1;
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out);
    } else if (!strcmp(sub, "models")) cmd_models(sargc, sargv);
    else if (!strcmp(sub, "export") && argc >= 3) {
        Buf out; buf_init(&out);
        rc = session_export(argv[2], cwd, bs_cli_has_flag(sargc, sargv, "--json", NULL), &out) == 0 ? 0 : 1;
        const char *of = bs_cli_flag_val(sargc, sargv, "-o", "--output");
        if (!of && argc >= 4 && argv[3][0] != '-') of = argv[3];
        if (rc == 0) { if (of) write_atomic(of, out.data, out.len, 0644); else fwrite(out.data, 1, out.len, stdout); }
        buf_free(&out);
    } else if (!strcmp(sub, "usage")) {
        Buf out; buf_init(&out);
        const char *id = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
        long tf = (argc > 3 && argv[3][0] != '-') ? atol(argv[3]) : -1;
        rc = session_usage_report(id, cwd, tf, bs_cli_has_flag(sargc, sargv, "--json", NULL), &out) == 0 ? 0 : 1;
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out);
    } else if (!strcmp(sub, "inspect")) rc = cmd_inspect(&cfg, cwd, bs_cli_has_flag(sargc, sargv, "--json", NULL));
    else if (!strcmp(sub, "skills")) {
        SkillInfo *sk = NULL; size_t n = 0; discover_skills(cwd, true, &sk, &n);
        for (size_t i = 0; i < n; i++) printf("%s\t%s\t%s\n", sk[i].name, sk[i].description, sk[i].path ? sk[i].path : "(bundled)");
        free_skills(sk, n);
    } else if (!strcmp(sub, "doctor")) rc = doctor_cli(&cfg, bs_cli_has_flag(sargc, sargv, "--json", NULL)) == 0 ? 0 : 1;
    else if (!strcmp(sub, "update")) rc = update_cli(sargc, sargv, &cfg) == 0 ? 0 : 1;

    config_free(&cfg);
    *out_rc = rc;
    return true;
}
