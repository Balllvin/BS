#include "bs_agent.h"
#include <termios.h>
static bool has_flag(int argc, char **argv, const char *a, const char *b) { for (int i = 0; i < argc; i++) { if (!strcmp(argv[i], "--")) break; if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b))) return true; } return false; }
static void *cli_realloc(void *p, size_t sz) { void *np = realloc(p, sz); if (!np) abort(); return np; }
static const char *flag_val(int argc, char **argv, const char *a, const char *b) {
    for (int i = 0; i < argc; i++) {
        if (!strcmp(argv[i], "--")) break;
        if ((a && !strcmp(argv[i], a)) || (b && !strcmp(argv[i], b))) return (i + 1 < argc) ? argv[i + 1] : NULL;
        size_t al = a ? strlen(a) : 0, bl = b ? strlen(b) : 0;
        if (a && !strncmp(argv[i], a, al) && argv[i][al] == '=') return argv[i] + al + 1;
        if (b && !strncmp(argv[i], b, bl) && argv[i][bl] == '=') return argv[i] + bl + 1;
    }
    return NULL;
}
static bool parse_u_strict(const char *s, unsigned long *out) {
    char *ep = NULL; errno = 0; unsigned long v = (s && s[0] && s[0] != '-') ? strtoul(s, &ep, 10) : 0;
    if (!s || !s[0] || s[0] == '-' || errno || !ep || *ep) return false;
    *out = v; return true;
}
static int cmd_version(int argc, char **argv) {
    if (has_flag(argc, argv, "--credits", NULL)) {
        Buf b; buf_init(&b);
        if (read_file_buf("CREDITS.md", 65536, &b) == 0) fwrite(b.data, 1, b.len, stdout); else printf("%s %s (MIT)\n", BS_NAME, BS_VERSION);
        buf_free(&b); return 0;
    }
    if (has_flag(argc, argv, "--json", NULL)) printf("{\"name\":\"%s\",\"command\":\"%s\",\"version\":\"%s\"}\n", BS_NAME, BS_COMMAND, BS_VERSION);
    else printf("%s %s\n", BS_NAME, BS_VERSION);
    return 0;
}
static int cmd_completions(int argc, char **argv) {
    const char *sh = argc > 0 ? argv[0] : "bash";
    const char *cmds = "login logout config providers peers sync harness models sessions export usage du inspect doctor mcp worktree update completions version";
    if (!strcmp(sh, "bash")) printf("_bscode(){ COMPREPLY=($(compgen -W \"%s\" -- \"${COMP_WORDS[COMP_CWORD]}\")); }; complete -F _bscode bscode\n", cmds);
    else if (!strcmp(sh, "zsh")) printf("#compdef bscode\n_arguments '1:cmd:(%s)'\n", cmds);
    else if (!strcmp(sh, "fish")) printf("complete -c bscode -f -a '%s'\n", cmds);
    else { fprintf(stderr, "bscode: unknown shell %s\n", sh); return 2; }
    return 0;
}
static int sessions_cli(const char *sub, int argc, char **argv, const char *cwd) {
    bool js = has_flag(argc, argv, "--json", NULL);
    if (!strcmp(sub, "du")) { Buf out; buf_init(&out); bs_disk_usage_report(js, &out); if (out.len) fwrite(out.data, 1, out.len, stdout); buf_free(&out); return 0; }
    if (!strcmp(sub, "export") && argc >= 1 && argv[0][0] != '-') {
        Buf out; buf_init(&out); int rc = session_export(argv[0], cwd, js, &out) == 0 ? 0 : 1;
        const char *of = flag_val(argc, argv, "-o", "--output"); if (!of && argc >= 2 && argv[1][0] != '-') of = argv[1];
        if (rc == 0) { if (of) { if (write_atomic(of, out.data, out.len, 0644) != 0) { perror("bscode: export"); rc = 1; } } else fwrite(out.data, 1, out.len, stdout); }
        buf_free(&out); return rc;
    }
    if (!strcmp(sub, "usage")) {
        Buf out; buf_init(&out); int rc = session_usage_report((argc >= 1 && argv[0][0] != '-') ? argv[0] : NULL, cwd, (argc >= 2 && argv[1][0] != '-') ? atol(argv[1]) : -1, js, &out) == 0 ? 0 : 1;
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out); return rc;
    }
    const char *act = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    bool all = has_flag(argc, argv, "--all", NULL);
    const char *lim_s = flag_val(argc, argv, "-n", "--limit");
    size_t lim = lim_s ? (size_t)strtoul(lim_s, NULL, 10) : 20;
    if (!strcmp(act, "list") || !strcmp(act, "search")) {
        const char *q = (!strcmp(act, "search") && argc >= 2) ? argv[1] : NULL;
        SessionMeta *items = NULL; size_t n = 0; session_list(cwd, all || q != NULL, q ? 200 : lim, &items, &n);
        Arena a; Buf out; if (js) { arena_init(&a, 4096); buf_init(&out); }
        Json *arr = js ? json_new_arr(&a) : NULL;
        for (size_t i = 0; i < n; i++) {
            if (q && !bs_fast_memmem_ci(items[i].id, strlen(items[i].id), q, strlen(q)) &&
                !bs_fast_memmem_ci(items[i].title, strlen(items[i].title), q, strlen(q)) &&
                !bs_fast_memmem_ci(items[i].first_prompt, strlen(items[i].first_prompt), q, strlen(q)) &&
                !bs_fast_memmem_ci(items[i].cwd, strlen(items[i].cwd), q, strlen(q))) continue;
            if (js) {
                Json *o = json_new_obj(&a); json_obj_set(&a, o, "id", json_new_str(&a, items[i].id));
                json_obj_set(&a, o, "cwd", json_new_str(&a, items[i].cwd)); json_obj_set(&a, o, "title", json_new_str(&a, items[i].title));
                json_obj_set(&a, o, "mtimeMs", json_new_num(&a, (double)items[i].mtime_ms));
                json_obj_set(&a, o, "size", json_new_num(&a, (double)items[i].size)); json_obj_set(&a, o, "turns", json_new_num(&a, (double)items[i].turns));
                json_arr_push(&a, arr, o);
            } else {
                const char *lbl = items[i].title[0] ? items[i].title : (items[i].first_prompt[0] ? items[i].first_prompt : "(empty)");
                printf("%-36s  %7lluB  %s  %s\n", items[i].id, (unsigned long long)items[i].size, items[i].cwd, lbl);
            }
        }
        if (js) { json_write(&out, arr); printf("%s\n", out.data); arena_free(&a); buf_free(&out); }
        free(items); return 0;
    }
    if (!strcmp(act, "rename") && argc >= 3) return session_rename(argv[1], argv[2]) == 0 ? 0 : 1;
    if ((!strcmp(act, "delete") || !strcmp(act, "rm")) && argc >= 2) return session_delete(argv[1], cwd) == 0 ? 0 : 1;
    if (!strcmp(act, "show") && argc >= 2) { Buf out; buf_init(&out); int rc = session_export(argv[1], cwd, js, &out); if (rc == 0) fwrite(out.data, 1, out.len, stdout); buf_free(&out); return rc == 0 ? 0 : 1; }
    fprintf(stderr, "Usage: bscode sessions list|search|rename|delete|show ...\n"); return 2;
}
static int cmd_login(int argc, char **argv, const BsConfig *cfg, bool is_keys_alias) {
    const char *prov = "openrouter", *key = NULL; int pos = 0;
    for (int i = 0; i < argc; i++) { if (argv[i][0] != '-') { if (pos == 0) prov = argv[i]; else if (pos == 1) key = argv[i]; pos++; } }
    if (is_keys_alias && pos == 0 && !has_flag(argc, argv, "--status", "--import-env")) { Buf out; buf_init(&out); list_stored_key_providers(&out); if (out.len) fwrite(out.data, 1, out.len, stdout); buf_free(&out); return 0; }
    if (has_flag(argc, argv, "--status", NULL)) { char *k = get_api_key(cfg, prov); printf("%s: %s\n", prov, k ? "configured" : "missing"); free(k); return k ? 0 : 1; }
    if (has_flag(argc, argv, "--import-env", NULL)) {
        char *k = get_api_key(cfg, prov);
        if (!k) { fprintf(stderr, "bscode: no env key found for %s\n", prov); return 1; }
        int rc = save_api_key(prov, k); free(k); return rc == 0 ? 0 : 1;
    }
    if (!key) {
        struct termios oldt, newt; bool noecho = isatty(STDIN_FILENO) && tcgetattr(STDIN_FILENO, &oldt) == 0;
        if (noecho) { fprintf(stderr, "Enter %s API key: ", prov); newt = oldt; newt.c_lflag &= ~(tcflag_t)ECHO; (void)tcsetattr(STDIN_FILENO, TCSANOW, &newt); }
        char buf[1024]; char *r = fgets(buf, sizeof(buf), stdin); if (noecho) { (void)tcsetattr(STDIN_FILENO, TCSANOW, &oldt); fputc('\n', stderr); }
        if (!r) return 1;
        trim_ascii(buf); return buf[0] ? (save_api_key(prov, buf) == 0 ? 0 : 1) : 1;
    }
    return save_api_key(prov, key) == 0 ? 0 : 1;
}
static int cmd_config(int argc, char **argv, BsConfig *cfg, const char *cwd) {
    bool proj = has_flag(argc, argv, "--project", NULL);
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "show";
    if (!strcmp(sub, "path")) { BsPaths p; bs_paths_get(&p); char pp[PATH_MAX]; printf("%s\n", proj ? (cfg->project_file ? cfg->project_file : (bs_path_join2(pp, sizeof(pp), cwd, ".bs/config.json") ? pp : ".bs/config.json")) : p.config_file); return 0; }
    if (!strcmp(sub, "show")) { Buf out; buf_init(&out); setting_show_all(cfg, &out); fwrite(out.data, 1, out.len, stdout); buf_free(&out); return 0; }
    if (!strcmp(sub, "get") && argc >= 2) { Buf out; buf_init(&out); int rc = setting_get(cfg, argv[1], &out); if (rc == 0) printf("%s\n", out.data ? out.data : ""); buf_free(&out); return rc == 0 ? 0 : 1; }
    if (!strcmp(sub, "set") && argc >= 3) { Buf err; buf_init(&err); if (setting_apply(cfg, argv[1], argv[2], proj, &err) != 0) { fprintf(stderr, "bscode: %s\n", err.data ? err.data : "invalid setting"); buf_free(&err); return 2; } buf_free(&err); return (proj ? config_save_project(cfg, cwd) : config_save_user(cfg)) == 0 ? 0 : 1; }
    if (!strcmp(sub, "unset") && argc >= 2) { if (proj) return config_unset_project_key(cwd, argv[1]) == 0 ? 0 : 2; Buf err; buf_init(&err); if (setting_unset(cfg, argv[1], &err) != 0) { fprintf(stderr, "bscode: %s\n", err.data ? err.data : "invalid setting"); buf_free(&err); return 2; } buf_free(&err); return config_save_user(cfg) == 0 ? 0 : 1; }
    fprintf(stderr, "Usage: bscode config show|path|get <k>|set <k> <v>|unset <k> [--project]\n"); return 2;
}
static void free_provider_fields(ProviderConfig *p) { free(p->name); free(p->base_url); free(p->preset); free(p->key_env); free(p->api); free(p->raw_json); str_list_free(p->models, p->n_models); free(p->tunnel_host); free(p->tunnel_remote_host); for (size_t i = 0; i < p->n_headers; i++) { free((char *)p->headers[i].name); free((char *)p->headers[i].value); } free(p->headers); }
static int cmd_providers(int argc, char **argv, BsConfig *cfg) {
    const char *sub = (argc > 0 && argv[0][0] != '-') ? argv[0] : "list";
    if (!strcmp(sub, "list")) {
        printf("openrouter%s (%s)\n", !strcmp(cfg->provider, "openrouter") ? " *" : "", BS_OPENROUTER_BASE);
        for (size_t i = 0; i < cfg->n_providers; i++)
            printf("%s%s (%s)\n", cfg->providers[i].name, !strcmp(cfg->provider, cfg->providers[i].name) ? " *" : "",
                   cfg->providers[i].base_url ? cfg->providers[i].base_url : "");
        return 0;
    }
    if (!strcmp(sub, "use") && argc >= 2) {
        const ProviderConfig *pc = config_find_provider(cfg, argv[1]);
        if (strcmp(argv[1], "openrouter") && !pc) { fprintf(stderr, "bscode: unknown provider %s\n", argv[1]); return 1; }
        free(cfg->provider); cfg->provider = bs_strdup(argv[1]);
        if (pc && pc->n_models > 0) { free(cfg->model); cfg->model = bs_strdup(pc->models[0]); }
        else if (!strcmp(argv[1], "openrouter")) { free(cfg->model); cfg->model = bs_strdup(BS_DEFAULT_MODEL); }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    if (!strcmp(sub, "detect")) {
        static const uint16_t ports[] = { 8098, 8766, 8097, 8199, 8080, 11434, 1234 };
        for (size_t i = 0; i < 7; i++) { char u[64]; snprintf(u, sizeof(u), "http://127.0.0.1:%u/v1/models", ports[i]); HttpResponse r; if (http_request("GET", u, NULL, 0, NULL, 0, NULL, 300, &r) == 0 && r.status == 200) printf("detected http://127.0.0.1:%u/v1\n", ports[i]); http_response_free(&r); }
        return 0;
    }
    if (!strcmp(sub, "vision") && argc >= 3) { char spec[256]; snprintf(spec, sizeof(spec), "%s:%s", argv[1], argv[2]); free(cfg->vision_model); cfg->vision_model = bs_strdup(spec); return config_save_user(cfg) == 0 ? 0 : 1; }
    if (!strcmp(sub, "reasoning")) { fprintf(stderr, "bscode: per-provider reasoning levels are not supported; use `bscode config set effort <lvl>`\n"); return 2; }
    if ((!strcmp(sub, "remove") || !strcmp(sub, "rm")) && argc >= 2) {
        for (size_t i = 0; i < cfg->n_providers; i++) if (!strcmp(cfg->providers[i].name, argv[1])) {
            free_provider_fields(&cfg->providers[i]);
            memmove(&cfg->providers[i], &cfg->providers[i + 1], (--cfg->n_providers - i) * sizeof(ProviderConfig));
            return config_save_user(cfg) == 0 ? 0 : 1;
        }
        fprintf(stderr, "bscode: unknown provider %s\n", argv[1]); return 1;
    }
    if (!strcmp(sub, "add") && argc >= 2) {
        const char *name = argv[1], *burl = flag_val(argc, argv, "--base-url", NULL);
        const char *tun = flag_val(argc, argv, "--ssh-tunnel", NULL), *mods = flag_val(argc, argv, "--models", NULL);
        bool nokey = has_flag(argc, argv, "--no-key", NULL);
        if (!burl && !tun) burl = provider_preset_base(name);
        ProviderConfig pc = {0}; pc.name = bs_strdup(name); pc.base_url = bs_strdup(burl ? burl : "http://127.0.0.1:8080/v1");
        pc.no_key = nokey || !strcmp(name, "ollama") || !strcmp(name, "lmstudio") || tun || is_loopback_url(pc.base_url);
        if (tun) {
            pc.has_tunnel = true; char tmp[256]; snprintf(tmp, sizeof(tmp), "%s", tun);
            char *c1 = strchr(tmp, ':');
            if (!c1 || c1 == tmp || !c1[1]) { fprintf(stderr, "bscode: invalid --ssh-tunnel %s (expected host:port)\n", tun); free_provider_fields(&pc); return 2; }
            *c1 = '\0'; pc.tunnel_host = bs_strdup(tmp);
            char *c2 = strchr(c1 + 1, ':');
            if (c2) { *c2 = '\0'; pc.tunnel_remote_host = bs_strdup(c1 + 1); pc.tunnel_remote_port = (uint16_t)atoi(c2 + 1); }
            else { pc.tunnel_remote_host = bs_strdup("127.0.0.1"); pc.tunnel_remote_port = (uint16_t)atoi(c1 + 1); }
            if (pc.tunnel_remote_port == 0) { fprintf(stderr, "bscode: invalid --ssh-tunnel port in %s\n", tun); free_provider_fields(&pc); return 2; }
            if (!burl) { char ub[64]; snprintf(ub, sizeof(ub), "http://127.0.0.1:%u/v1", pc.tunnel_remote_port); free(pc.base_url); pc.base_url = bs_strdup(ub); }
        }
        if (mods) for (const char *p = mods; *p; ) {
            const char *c = strchr(p, ','); size_t l = c ? (size_t)(c - p) : strlen(p);
            pc.models = (char **)cli_realloc(pc.models, (pc.n_models + 1) * sizeof(char *));
            pc.models[pc.n_models] = (char *)malloc(l + 1); memcpy(pc.models[pc.n_models], p, l); pc.models[pc.n_models++][l] = '\0';
            if (!c) break; else p = c + 1;
        }
        ssize_t upd = -1;
        for (size_t i = 0; i < cfg->n_providers; i++) if (!strcmp(cfg->providers[i].name, name)) { upd = (ssize_t)i; break; }
        if (upd >= 0) { free_provider_fields(&cfg->providers[upd]); cfg->providers[upd] = pc; }
        else { cfg->providers = (ProviderConfig *)cli_realloc(cfg->providers, (cfg->n_providers + 1) * sizeof(ProviderConfig)); cfg->providers[cfg->n_providers++] = pc; }
        return config_save_user(cfg) == 0 ? 0 : 1;
    }
    fprintf(stderr, "Usage: bscode providers list|use|add|remove|detect ...\n"); return 2;
}
static void cmd_models(int argc, char **argv) {
    Buf out; buf_init(&out);
    list_curated_models(has_flag(argc, argv, "--live", NULL), has_flag(argc, argv, "--vision", NULL), &out);
    if (has_flag(argc, argv, "--json", NULL)) {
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
    } else fwrite(out.data, 1, out.len, stdout);
    if (has_flag(argc, argv, "--check", NULL)) printf("checked curated model catalog: ok\n");
    buf_free(&out);
}
static bool try_subcmd(int argc, char **argv, const char *cwd, const char *cwd_opt, bool cwd_ok, int *out_rc) {
    static const char *const SUBS[] = {
        "login","logout","keys","config","providers","provider","peers","sync","peerd","peerd-cred","harness","harnesses",
        "models","sessions","export","usage","du","inspect","doctor","mcp","worktree","update","skills", NULL
    };
    if (argc < 2) return false;
    const char *sub = argv[1]; bool found = false;
    for (int i = 0; SUBS[i]; i++) if (!strcmp(sub, SUBS[i])) { found = true; break; }
    if (!found) return false;
    if (!cwd_ok && chdir(cwd_opt) != 0) { perror("bscode: chdir"); *out_rc = 2; return true; }
    int sargc = argc - 2; char **sargv = argv + 2;
    if (!strcmp(sub, "peerd")) { const char *b = flag_val(sargc, sargv, "--bind", NULL); *out_rc = peerd_run(b ? b : "0.0.0.0:7473") == 0 ? 0 : 1; return true; }
    if (!strcmp(sub, "peerd-cred")) { const char *ps = flag_val(sargc, sargv, "--port", NULL); unsigned long pv = BS_PEERD_DEFAULT_PORT; if (ps && (!parse_u_strict(ps, &pv) || pv == 0 || pv > 65535UL)) { fprintf(stderr, "bscode: invalid --port %s\n", ps); *out_rc = 2; return true; } *out_rc = peerd_print_cred((uint16_t)pv) == 0 ? 0 : 1; return true; }
    if (!strcmp(sub, "sessions") || !strcmp(sub, "du") || !strcmp(sub, "export") || !strcmp(sub, "usage")) {
        *out_rc = sessions_cli(sub, sargc, sargv, cwd); return true;
    }
    if (!strcmp(sub, "worktree")) { *out_rc = worktree_cli(sargc, sargv); return true; }
    if (!strcmp(sub, "mcp")) { *out_rc = mcp_cli(sargc, sargv); return true; }
    if (!strcmp(sub, "peers")) { *out_rc = peers_cli(sargc, sargv); return true; }
    if (!strcmp(sub, "harness") || !strcmp(sub, "harnesses")) { *out_rc = harness_cli(sargc, sargv, cwd); return true; }
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true); int rc = 0;
    if (!strcmp(sub, "config")) rc = cmd_config(sargc, sargv, &cfg, cwd);
    else if (!strcmp(sub, "login") || !strcmp(sub, "keys")) rc = cmd_login(sargc, sargv, &cfg, !strcmp(sub, "keys"));
    else if (!strcmp(sub, "logout")) rc = remove_api_key(argc > 2 && argv[2][0] != '-' ? argv[2] : "openrouter", has_flag(sargc, sargv, "--all", NULL)) == 0 ? 0 : 1;
    else if (!strcmp(sub, "providers") || !strcmp(sub, "provider")) rc = cmd_providers(sargc, sargv, &cfg);
    else if (!strcmp(sub, "sync")) {
        Buf out; buf_init(&out); const char *ss = flag_val(sargc, sargv, "--since", NULL), *pn = (argc > 2 && argv[2][0] != '-') ? argv[2] : NULL;
        rc = peers_sync(&cfg, pn, has_flag(sargc, sargv, "--pull", NULL), has_flag(sargc, sargv, "--push", NULL),
                        has_flag(sargc, sargv, "--cwd", NULL) ? cwd : NULL, has_flag(sargc, sargv, "--all", NULL),
                        ss ? strtoull(ss, NULL, 10) : 0, has_flag(sargc, sargv, "--include-tmp", NULL),
                        has_flag(sargc, sargv, "--dry-run", NULL), has_flag(sargc, sargv, "--json", NULL), &out) == 0 ? 0 : 1;
        if (out.len) fwrite(out.data, 1, out.len, stdout);
        buf_free(&out);
    } else if (!strcmp(sub, "models")) cmd_models(sargc, sargv);
    else if (!strcmp(sub, "inspect")) rc = inspect_cli(&cfg, cwd, has_flag(sargc, sargv, "--json", NULL));
    else if (!strcmp(sub, "skills")) {
        SkillInfo *sk = NULL; size_t n = 0; discover_skills(cwd, true, &sk, &n);
        for (size_t i = 0; i < n; i++) printf("%s\t%s\t%s\n", sk[i].name, sk[i].description, sk[i].path ? sk[i].path : "(bundled)");
        free_skills(sk, n);
    } else if (!strcmp(sub, "doctor")) rc = doctor_cli(&cfg, has_flag(sargc, sargv, "--json", NULL)) == 0 ? 0 : 1;
    else if (!strcmp(sub, "update")) rc = update_cli(sargc, sargv, &cfg) == 0 ? 0 : 1;
    config_free(&cfg); *out_rc = rc; return true;
}
static void print_help(void) {
    printf("BS (%s) %s - terminal coding agent\n\nUsage:\n  %s [options] [prompt]\n  %s <subcommand> [args]\n\n"
           "Subcommands: login|logout|config|providers|peers|sync|peerd|harness|models|sessions|export|usage|du|inspect|doctor|mcp|worktree|update|completions|version\n\n"
           "Options:\n"
           "  -p, --print              Run headless (--output-format plain|json|streaming-json|stream-json, --timeout <s>, --no-mcp, --allow-declines)\n"
           "  -m, --model <spec>       Model ([provider:]model)  --provider <name>  --harness <name>  --lora <a>  --reasoning <mode>  -e, --effort <lvl>  --variant <v>\n"
           "  --permission-mode <m>    plan|ask|auto|dont-ask|always-approve  (--yolo / --always-approve)\n"
           "  --sandbox <p>            workspace|read-only|strict|off  (--tool-network, --allow/--deny <rule>)\n"
           "  -H, --remote <host>      Run on SSH remote host  --local  --max-agents <n>  --max-total-agents <n>\n"
           "  -r, --resume [q]         Resume session  -c, --continue  -w, --worktree[=name]  -C, --cwd <dir>\n"
           "  -i, --image|--pdf <p>    Attach media  --no-alt-screen  --no-mouse  -v, --version  -h, --help\n",
           BS_COMMAND, BS_VERSION, BS_COMMAND, BS_COMMAND);
}
static volatile sig_atomic_t g_headless_cancel = 0, g_headless_sig = 0, g_headless_timed_out = 0;
static void on_headless_sig(int sig) { if (sig == SIGALRM) { g_headless_timed_out = 1; } else { g_headless_sig = sig; } g_headless_cancel = 1; }
typedef struct { bool allow_declines, streaming_json, plain_mode; FILE *trace_fp; pthread_mutex_t mu; } HeadlessCtx;
static ApprovalDecision headless_approve(const ApprovalRequest *req, void *vctx) { (void)req; (void)vctx; return APPROVE_DENY; }
static void headless_event(const AgentUiEvent *ev, void *vctx) {
    HeadlessCtx *hc = (HeadlessCtx *)vctx;
    if (hc->streaming_json || hc->trace_fp) {
        Buf line; buf_init(&line); buf_printf(&line, "{\"type\":\"");
        json_escape_append(&line, ev->kind ? ev->kind : "", ev->kind ? strlen(ev->kind) : 0); buf_push_c(&line, '"');
        if (ev->tool) { buf_puts(&line, ",\"tool\":\""); json_escape_append(&line, ev->tool, strlen(ev->tool)); buf_push_c(&line, '"'); }
        if (ev->text) { buf_puts(&line, ",\"text\":\""); json_escape_append(&line, ev->text, strlen(ev->text)); buf_push_c(&line, '"'); }
        if (ev->stats && ev->stats->has_stats) {
            const LiveStats *st = ev->stats;
            buf_printf(&line, ",\"stats\":{\"prompt_tokens\":%llu,\"cached_tokens\":%llu,\"completion_tokens\":%llu,\"cache_hit_pct\":%.1f,\"decode_tok_s\":%.1f,\"ttft_ms\":%.1f",
                       (unsigned long long)st->prompt_tokens, (unsigned long long)st->cached_tokens,
                       (unsigned long long)st->completion_tokens, st->cache_hit_pct, st->decode_tok_s, st->ttft_ms);
            if (st->dory_routed_loops > 0) buf_printf(&line, ",\"dory_routed_loops\":%llu", (unsigned long long)st->dory_routed_loops);
            buf_push_c(&line, '}');
        }
        buf_puts(&line, "}\n"); pthread_mutex_lock(&hc->mu);
        if (hc->streaming_json) { fwrite(line.data, 1, line.len, stdout); fflush(stdout); }
        if (hc->trace_fp) fwrite(line.data, 1, line.len, hc->trace_fp);
        pthread_mutex_unlock(&hc->mu); buf_free(&line);
    }
    if (hc->plain_mode) {
        if (!strcmp(ev->kind, "tool_start") && ev->tool) fprintf(stderr, "\xe2\x86\x92 %s\n", ev->tool);
        else if (!strcmp(ev->kind, "error") && ev->text) fprintf(stderr, "bscode: %s\n", ev->text);
    }
}
static void free_cfg_exit(BsConfig *c, int code) { config_free(c); exit(code); }
static void sh_quote_append(Buf *b, const char *s) {
    buf_push_c(b, '\'');
    for (const char *p = s ? s : ""; *p; p++) { if (*p == '\'') buf_puts(b, "'\\''"); else buf_push_c(b, *p); }
    buf_push_c(b, '\'');
}
static bool is_local_host_alias(const BsConfig *cfg, const char *rh) {
    if (!rh || !rh[0] || !strcasecmp(rh, "local") || !strcasecmp(rh, "localhost") || !strcmp(rh, "127.0.0.1")) return true;
    char hn[256] = {0}; if (gethostname(hn, sizeof(hn) - 1) == 0 && hn[0]) {
        if (!strcasecmp(rh, hn)) return true;
        char *dot = strchr(hn, '.'); if (dot) *dot = '\0';
        if (!strcasecmp(rh, hn)) return true;
    }
    return (sizeof(void *) && !strcasecmp(rh, "mac") && !config_find_peer(cfg, "mac") && !strcmp(BS_OS_NAME, "macos"));
}
static void exec_remote_host(BsConfig *cfg, const char *cwd, bool explicit_cwd, int argc, char **argv, Buf *prompt) {
    if (is_local_host_alias(cfg, cfg->remote_host)) return;
    const PeerConfig *pr = config_find_peer(cfg, cfg->remote_host);
    const char *target = (pr && pr->ssh && pr->ssh[0]) ? pr->ssh : cfg->remote_host;
    if (!peers_valid_ssh_host(target)) { fprintf(stderr, "bscode: invalid remote host: %s\n", target); buf_free(prompt); free_cfg_exit(cfg, 2); }
    Buf rcmd; buf_init(&rcmd);
    char eh[128], ch[128]; tui_host_names(cfg, eh, ch);
    buf_puts(&rcmd, "export PATH=\"$HOME/.local/bin:$HOME/.cargo/bin:/opt/homebrew/bin:/usr/local/bin:$PATH\" BS_REMOTE_ACTIVE=1");
    if (ch[0]) { buf_puts(&rcmd, " BS_CLIENT_HOST="); sh_quote_append(&rcmd, ch); }
    buf_push_c(&rcmd, ';');
    if (!explicit_cwd) {
        const char *home = getenv("HOME"); size_t cl = strlen(cwd), hl = home ? strlen(home) : 0;
        while (hl > 1 && home[hl - 1] == '/') hl--;
        if ((cl >= 12 && !strcmp(cwd + cl - 12, "/src/solsten")) || strstr(cwd, "/src/solsten/"))
            buf_puts(&rcmd, " cd \"$HOME/src\" 2>/dev/null || cd \"$HOME\";");
        else if (home && hl > 0 && !strncmp(cwd, home, hl) && cwd[hl] == '/') {
            const char *rel = cwd + hl + 1;
            buf_puts(&rcmd, " cd \"$HOME\"/"); sh_quote_append(&rcmd, rel);
            buf_puts(&rcmd, !strncmp(rel, "src/", 4) ? " 2>/dev/null || cd \"$HOME/src\" 2>/dev/null || cd \"$HOME\";" : " 2>/dev/null || cd \"$HOME\";");
        } else if (home && hl > 0 && cl == hl && !strncmp(cwd, home, hl)) buf_puts(&rcmd, " cd \"$HOME\";");
        else { buf_puts(&rcmd, " cd "); sh_quote_append(&rcmd, cwd); buf_puts(&rcmd, " 2>/dev/null || cd \"$HOME\";"); }
    }
    buf_puts(&rcmd, " exec bscode");
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i];
        if (!strcmp(a, "--local") || !strncmp(a, "--remote=", 9) || !strncmp(a, "-H=", 3)) continue;
        if (!strcmp(a, "--remote") || !strcmp(a, "-H")) { i += (i + 1 < argc); continue; }
        buf_push_c(&rcmd, ' '); sh_quote_append(&rcmd, a);
    }
    bool use_pty = isatty(STDIN_FILENO) && isatty(STDOUT_FILENO);
    char *ssh_argv[] = { "ssh", "-q", use_pty ? "-t" : "-T", "--", (char *)target, rcmd.data, NULL };
    if (use_pty) { int rc = bs_remote_ssh_pty(ssh_argv); buf_free(&rcmd); buf_free(prompt); free_cfg_exit(cfg, rc); }
    execvp("ssh", ssh_argv);
    perror("bscode: ssh"); buf_free(&rcmd); buf_free(prompt); free_cfg_exit(cfg, 127);
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    const char *cwd_opt = flag_val(argc - 1, argv + 1, "-C", "--cwd"); char cwd[PATH_MAX];
    bool cwd_ok = !cwd_opt || chdir(cwd_opt) == 0;
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");
    if (argc >= 2 && (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version"))) { printf("%s %s\n", BS_NAME, BS_VERSION); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) { print_help(); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "version") || !strcmp(argv[1], "about"))) return cmd_version(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "credits")) { char *a[] = { "--credits" }; return cmd_version(1, a); }
    if (argc >= 2 && !strcmp(argv[1], "completions")) return cmd_completions(argc - 2, argv + 2);
    int sub_rc = 0;
    if (try_subcmd(argc, argv, cwd, cwd_opt, cwd_ok, &sub_rc)) return sub_rc;

    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true);
    bool headless = false, allow_declines = false, cont_latest = false, no_session = false, force_local = false;
    bool no_alt = false, no_mouse = false, ascii = false, dis_web = false, explicit_yolo = false, use_wt = false; unsigned timeout_sec = 0;
    const char *fmt = "plain", *prompt_file = NULL, *resume_q = NULL, *trace_out = NULL;
    const char *rules_extra = NULL, *tools_csv = NULL, *dis_tools_csv = NULL, *wt_name = NULL, *wt_ref = NULL, *img_paths[64];
    ImageAttachment imgs[64]; size_t n_imgs = 0, n_img_paths = 0; Buf prompt; buf_init(&prompt);

    bool end_opts = false;
    for (int i = 1; i < argc; i++) {
        const char *a = argv[i], *eq = strchr(a, '='); char opt_buf[64]; const char *opt = a, *eq_val = NULL;
        if (!end_opts && !strcmp(a, "--")) { end_opts = true; continue; }
        if (end_opts) { if (prompt.len) buf_push_c(&prompt, ' '); buf_puts(&prompt, a); continue; }
        if (eq && a[0] == '-' && (size_t)(eq - a) < sizeof(opt_buf)) { memcpy(opt_buf, a, (size_t)(eq - a)); opt_buf[eq - a] = '\0'; opt = opt_buf; eq_val = eq + 1; }
        if (!strcmp(a, "-p") || !strcmp(a, "--print") || !strcmp(a, "--single")) headless = true;
        else if (!strcmp(a, "--allow-declines")) allow_declines = true;
        else if (!strcmp(a, "--no-session")) no_session = true; else if (!strcmp(a, "--no-mcp")) cfg.no_mcp = true;
        else if (!strcmp(a, "--no-alt-screen")) no_alt = true; else if (!strcmp(a, "--no-mouse")) no_mouse = true;
        else if (!strcmp(a, "--ascii")) ascii = true;
        else if (!strcmp(a, "--no-plan")) cfg.plan_mode = false;
        else if (!strcmp(a, "--no-auto-update")) cfg.update_check = false;
        else if (!strcmp(a, "--disable-web-search")) dis_web = true;
        else if (!strcmp(a, "--agents-skills")) cfg.agents_skills = true;
        else if (!strcmp(a, "--tool-network")) cfg.tool_network = true;
        else if (!strcmp(a, "--local")) force_local = true;
        else if (!strcmp(a, "--always-approve") || !strcmp(a, "--yolo") || !strcmp(a, "--dangerously-skip-permissions")) { explicit_yolo = true; free(cfg.mode); cfg.mode = bs_strdup("always-approve"); }
        else if (!strcmp(a, "-c") || !strcmp(a, "--continue")) cont_latest = true;
        else if (!strcmp(opt, "-w") || !strcmp(opt, "--worktree")) { use_wt = true; if (eq_val) wt_name = eq_val; else if (i + 1 < argc && argv[i + 1][0] != '-') wt_name = argv[++i]; }
        else if (!strcmp(opt, "-r") || !strcmp(opt, "--resume")) { if (eq_val) resume_q = eq_val; else if (i + 1 < argc && argv[i + 1][0] != '-') resume_q = argv[++i]; else cont_latest = true; }
        else if (a[0] == '-' && (eq_val || i + 1 < argc)) {
            const char *v = eq_val ? eq_val : argv[++i];
            if (!strcmp(opt, "--prompt-file")) prompt_file = v;
            else if (!strcmp(opt, "--output-format")) { if (!strcmp(v, "stream-json")) v = "streaming-json"; if (strcmp(v, "plain") && strcmp(v, "json") && strcmp(v, "streaming-json")) { fprintf(stderr, "bscode: unknown --output-format %s (expected plain|json|streaming-json|stream-json)\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } fmt = v; }
            else if (!strcmp(opt, "--trace-out")) trace_out = v;
            else if (!strcmp(opt, "--timeout")) { char *ep = NULL; errno = 0; unsigned long tv = strtoul(v, &ep, 10); if (errno || !v[0] || v[0] == '-' || !ep || *ep || tv > UINT_MAX) { fprintf(stderr, "bscode: invalid --timeout %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } timeout_sec = (unsigned)tv; }
            else if (!strcmp(opt, "--worktree-ref")) wt_ref = v;
            else if (!strcmp(opt, "--provider")) { free(cfg.provider); cfg.provider = bs_strdup(v); }
            else if (!strcmp(opt, "-m") || !strcmp(opt, "--model")) { free(cfg.model); cfg.model = bs_strdup(v); }
            else if (!strcmp(opt, "-e") || !strcmp(opt, "--effort") || !strcmp(opt, "--reasoning-effort")) {
                char eb[32]; if (!resolve_effort(v, eb, sizeof(eb))) { fprintf(stderr, "bscode: unknown effort %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
                free(cfg.effort); cfg.effort = bs_strdup(eb);
            } else if (!strcmp(opt, "--variant")) { if (v[0] && strcmp(v, "off") && strcmp(v, "none") && strcmp(v, "nitro") && strcmp(v, "floor") && strcmp(v, "exacto")) { fprintf(stderr, "bscode: unknown variant %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } free(cfg.model_variant); cfg.model_variant = bs_strdup(v); }
            else if (!strcmp(opt, "--harness")) { const char *cn = harness_canonical_name(&cfg, v); if (!cn) { fprintf(stderr, "bscode: unknown harness %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } free(cfg.harness); cfg.harness = bs_strdup(cn); cfg.harness_explicit = true; } else if (!strcmp(opt, "--lora")) { if (!bs_lora_valid(v)) { fprintf(stderr, "bscode: invalid lora adapter %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } free(cfg.lora_override); cfg.lora_override = (!v[0] || !strcasecmp(v, "inherit")) ? NULL : bs_strdup(v); } else if (!strcmp(opt, "--harness-mode")) { if (strcmp(v, "ptc") && strcmp(v, "ptc-only") && strcmp(v, "standard")) { fprintf(stderr, "bscode: unknown --harness-mode %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } free(cfg.harness_mode); cfg.harness_mode = bs_strdup(v); }
            else if (!strcmp(opt, "--reasoning") || !strcmp(opt, "--reasoning-display")) { bool ok = false; uint8_t rm = harness_parse_reasoning(v, false, &ok); if (!ok) { fprintf(stderr, "bscode: unknown reasoning mode %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } free(cfg.reasoning_display); cfg.reasoning_display = bs_strdup(harness_reasoning_name(rm)); cfg.show_thinking = strcmp(cfg.reasoning_display, "hidden") != 0; }
            else if (!strcmp(opt, "--team")) cfg.team = strcmp(v, "off") != 0;
            else if (!strcmp(opt, "--max-agents")) { unsigned long mv = 0; if (!strcmp(v, "off")) cfg.max_agents = 0; else if (!parse_u_strict(v, &mv)) { fprintf(stderr, "bscode: invalid --max-agents %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } else cfg.max_agents = (size_t)mv; }
            else if (!strcmp(opt, "--max-total-agents")) { unsigned long mv = 0; if (!strcmp(v, "off") || !strcmp(v, "unlimited")) cfg.max_total_agents = 0; else if (!parse_u_strict(v, &mv)) { fprintf(stderr, "bscode: invalid --max-total-agents %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); } else cfg.max_total_agents = (size_t)mv; }
            else if (!strcmp(opt, "--remote") || !strcmp(opt, "-H")) { free(cfg.remote_host); cfg.remote_host = (!v[0] || !strcmp(v, "off") || !strcmp(v, "none")) ? NULL : bs_strdup(v); }
            else if (!strcmp(opt, "--permission-mode")) {
                bool ok = false; ModeId m = parse_mode_id(v, &ok);
                if (!ok) { fprintf(stderr, "bscode: unknown permission mode %s\n", v); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
                explicit_yolo = explicit_yolo || (m == MODE_ALWAYS_APPROVE); free(cfg.mode); cfg.mode = bs_strdup(mode_id_name(m));
            } else if (!strcmp(opt, "--sandbox")) { Buf eb; buf_init(&eb); if (setting_apply(&cfg, "sandbox", v, false, &eb) != 0) { fprintf(stderr, "bscode: %s\n", eb.data ? eb.data : "invalid --sandbox"); buf_free(&eb); buf_free(&prompt); free_cfg_exit(&cfg, 2); } buf_free(&eb); }
            else if (!strcmp(opt, "--allow")) { cfg.allow_rules = (char **)cli_realloc(cfg.allow_rules, (cfg.n_allow_rules + 1) * sizeof(char *)); cfg.allow_rules[cfg.n_allow_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--deny")) { cfg.deny_rules = (char **)cli_realloc(cfg.deny_rules, (cfg.n_deny_rules + 1) * sizeof(char *)); cfg.deny_rules[cfg.n_deny_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--tools")) tools_csv = v;
            else if (!strcmp(opt, "--disallowed-tools") || !strcmp(opt, "--disallowedTools")) dis_tools_csv = v;
            else if (!strcmp(opt, "--rules") || !strcmp(opt, "--append-system-prompt")) rules_extra = v;
            else if (!strcmp(opt, "-i") || !strcmp(opt, "--image") || !strcmp(opt, "--pdf") || !strcmp(opt, "--file")) { if (n_img_paths < 64) img_paths[n_img_paths++] = v; }
            else if (strcmp(opt, "-C") && strcmp(opt, "--cwd")) { fprintf(stderr, "bscode: unknown option: %s\n", a); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
        } else if (a[0] == '-') { fprintf(stderr, "bscode: unknown option: %s\n", a); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
        else { if (prompt.len) buf_push_c(&prompt, ' '); buf_puts(&prompt, a); }
    }
    const char *ra = getenv("BS_REMOTE_ACTIVE");
    if (!force_local && cfg.remote_host && cfg.remote_host[0] && !(ra && ra[0])) exec_remote_host(&cfg, cwd, cwd_opt != NULL, argc, argv, &prompt);
    if (!cwd_ok && chdir(cwd_opt) != 0) { perror("bscode: chdir"); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
    for (size_t i = 0; i < n_img_paths; i++) {
        char err[256]; if (load_image_attachment(img_paths[i], &imgs[n_imgs], err, sizeof(err)) != 0) { fprintf(stderr, "bscode: %s\n", err); for (size_t j = 0; j < n_imgs; j++) image_attachment_free(&imgs[j]); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
        n_imgs++;
    }
    if (!cfg.plan_mode && cfg.mode && !strcmp(cfg.mode, "plan")) { free(cfg.mode); cfg.mode = bs_strdup("ask"); }
    if (headless && !explicit_yolo && cfg.mode && !strcmp(cfg.mode, "always-approve")) { free(cfg.mode); cfg.mode = bs_strdup("ask"); }
    if (prompt_file) {
        Buf pf; buf_init(&pf); if (read_file_buf(prompt_file, 4 * 1024 * 1024, &pf) != 0) { fprintf(stderr, "bscode: cannot read %s\n", prompt_file); buf_free(&pf); buf_free(&prompt); free_cfg_exit(&cfg, 2); }
        buf_clear(&prompt); buf_push(&prompt, pf.data, pf.len); buf_free(&pf);
    }
    if (use_wt) {
        char wt_dir[PATH_MAX]; if (worktree_create_dir(wt_name, wt_ref, wt_dir, sizeof(wt_dir)) != 0 || chdir(wt_dir) != 0) { fprintf(stderr, "bscode: failed to create/enter worktree\n"); buf_free(&prompt); free_cfg_exit(&cfg, 1); }
        snprintf(cwd, sizeof(cwd), "%s", wt_dir);
    }
    if (headless) { struct sigaction sa = {0}; sa.sa_handler = on_headless_sig; sigaction(SIGINT, &sa, NULL); sigaction(SIGTERM, &sa, NULL); sigaction(SIGALRM, &sa, NULL); }
    AgentSession sess;
    if (agent_start(&sess, &cfg, cwd, resume_q, cont_latest, no_session) != 0) {
        if (resume_q && *resume_q) fprintf(stderr, "bscode: session not found: %s\n", resume_q);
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
            while ((r = fread(tmp, 1, sizeof(tmp), stdin)) > 0) { if (prompt.len + r > (16U << 20)) { fprintf(stderr, "bscode: stdin exceeded 16 MiB\n"); exit_code = 2; buf_clear(&prompt); break; } buf_push(&prompt, tmp, r); }
        }
        if (exit_code != 0) {}
        else if (!prompt.len) { if (g_headless_cancel) { exit_code = g_headless_sig ? (128 + (int)g_headless_sig) : 130; } else { fprintf(stderr, "bscode: -p requires a prompt\n"); exit_code = 2; } }
        else {
            HeadlessCtx hc = { allow_declines, !strcmp(fmt, "streaming-json"), !strcmp(fmt, "plain"), trace_out ? fopen(trace_out, "w") : NULL, PTHREAD_MUTEX_INITIALIZER };
            if (trace_out && !hc.trace_fp) { perror("bscode: --trace-out"); exit_code = 2; }
            else {
            sess.tctx.approve_cb = headless_approve; sess.tctx.cancel_flag = &g_headless_cancel; sess.ev_cb = headless_event; sess.ev_ctx = &hc;
            Buf final; buf_init(&final); LlmErrorCode ec = LLM_OK;
            if (timeout_sec > 0) { alarm(timeout_sec); } int rc = agent_run_turn(&sess, prompt.data, imgs, n_imgs, &final, &ec); if (timeout_sec > 0) { alarm(0); } if (rc != 0 && g_headless_timed_out) { snprintf(sess.last_err, sizeof(sess.last_err), "timed out after %us", timeout_sec); }
            if (hc.streaming_json || hc.trace_fp) {
                Buf td; buf_init(&td); buf_printf(&td, "{\"type\":\"turn_done\",\"ok\":%s,\"sessionId\":\"%s\"}\n", rc == 0 ? "true" : "false", sess.session_id);
                pthread_mutex_lock(&hc.mu); if (hc.streaming_json) { fwrite(td.data, 1, td.len, stdout); fflush(stdout); } if (hc.trace_fp) fwrite(td.data, 1, td.len, hc.trace_fp); pthread_mutex_unlock(&hc.mu); buf_free(&td);
            }
            if (!strcmp(fmt, "json")) {
                Arena a; arena_init(&a, 4096); Json *o = json_new_obj(&a);
                json_obj_set(&a, o, "ok", json_new_bool(&a, rc == 0)); json_obj_set(&a, o, "text", json_new_str(&a, final.data ? final.data : ""));
                const char *em = sess.effective_model[0] ? sess.effective_model : sess.model;
                json_obj_set(&a, o, "sessionId", json_new_str(&a, sess.session_id)); json_obj_set(&a, o, "model", json_new_str(&a, em)); json_obj_set(&a, o, "baseModel", json_new_str(&a, sess.model)); json_obj_set(&a, o, "lora", json_new_str(&a, sess.active_lora)); json_obj_set(&a, o, "harness", json_new_str(&a, sess.harness));
                if (sess.last_stats.has_stats) {
                    Json *js = json_new_obj(&a);
                    json_obj_set(&a, js, "prompt_tokens", json_new_num(&a, (double)sess.last_stats.prompt_tokens)); json_obj_set(&a, js, "cached_tokens", json_new_num(&a, (double)sess.last_stats.cached_tokens));
                    json_obj_set(&a, js, "completion_tokens", json_new_num(&a, (double)sess.last_stats.completion_tokens)); json_obj_set(&a, js, "cache_hit_pct", json_new_num(&a, sess.last_stats.cache_hit_pct));
                    json_obj_set(&a, js, "decode_tok_s", json_new_num(&a, sess.last_stats.decode_tok_s)); json_obj_set(&a, js, "avg_tok_s", json_new_num(&a, sess.avg_tok_s)); json_obj_set(&a, js, "avg_ttft_ms", json_new_num(&a, sess.avg_ttft_ms)); if (sess.last_stats.dory_routed_loops > 0) json_obj_set(&a, js, "dory_routed_loops", json_new_num(&a, (double)sess.last_stats.dory_routed_loops));
                    json_obj_set(&a, o, "stats", js);
                }
                if (ec != LLM_OK) { json_obj_set(&a, o, "code", json_new_str(&a, llm_error_code_str(ec))); } if (rc != 0 && sess.last_err[0]) { json_obj_set(&a, o, "error", json_new_str(&a, sess.last_err)); }
                Buf jb; buf_init(&jb); json_write(&jb, o); printf("%s\n", jb.data); buf_free(&jb); arena_free(&a);
            } else if (!strcmp(fmt, "plain") && final.len) {
                printf("%s%s", final.data, final.data[final.len - 1] == '\n' ? "" : "\n");
                fprintf(stderr, "[BS] end_turn · model %s · harness %s · via %s · session %s\n", sess.effective_model[0] ? sess.effective_model : sess.model, sess.harness, sess.transport[0] ? sess.transport : "direct", sess.session_id);
            } else if (!strcmp(fmt, "plain") && rc != 0 && g_headless_timed_out && sess.last_err[0]) { fprintf(stderr, "bscode: %s\n", sess.last_err); }
            if (hc.trace_fp) fclose(hc.trace_fp);
            pthread_mutex_destroy(&hc.mu);
            exit_code = (rc != 0 && g_headless_timed_out) ? 124 : (rc != 0 && g_headless_sig) ? (128 + (int)g_headless_sig) : (ec == LLM_NO_IMAGE_INPUT) ? 4 : (sess.any_declined && !allow_declines) ? 3 : (rc != 0) ? 1 : 0;
            buf_free(&final); } }
    } else {
        const char *asc_env = getenv("BS_ASCII"), *nom_env = getenv("BS_NO_MOUSE");
        exit_code = tui_run(&sess, prompt.len ? prompt.data : NULL, imgs, n_imgs, no_alt,
                            no_mouse || (nom_env && !strcmp(nom_env, "1")), ascii || (asc_env && !strcmp(asc_env, "1")));
        if (exit_code == 0 && !no_session && sess.session_id[0] && sess.session_file[0] && isatty(STDERR_FILENO))
            fprintf(stderr, "Resume: bscode -r %s\n", sess.session_id);
    }
    for (size_t i = 0; i < n_imgs; i++) image_attachment_free(&imgs[i]);
    agent_shutdown(&sess); buf_free(&prompt); config_free(&cfg); http_pool_clear();
    return exit_code;
}
