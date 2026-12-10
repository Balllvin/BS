#include "bs.h"

void *bs_cli_realloc(void *p, size_t sz);
const char *bs_cli_flag_val(int argc, char **argv, const char *a, const char *b);
int bs_cli_cmd_version(int argc, char **argv);
int bs_cli_cmd_completions(int argc, char **argv);
bool bs_cli_try_subcmd(int argc, char **argv, const char *cwd, int *out_rc);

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
           "  -i, --image <path>       Attach image or PDF (repeatable)\n"
           "  --pdf, --file <path>     Attach PDF or image (repeatable)\n"
           "  --no-alt-screen          Disable alternate screen in TUI\n"
           "  --no-mouse               Disable mouse tracking in TUI\n"
           "  -v, --version            Show version\n"
           "  -h, --help               Show help\n",
           BS_COMMAND, BS_VERSION, BS_COMMAND, BS_COMMAND);
}

static void free_cfg_exit(BsConfig *c, int code) { config_free(c); exit(code); }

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
        if (ev->stats && ev->stats->has_stats) {
            const LiveStats *st = ev->stats;
            buf_printf(&line, ",\"stats\":{\"prompt_tokens\":%llu,\"cached_tokens\":%llu,\"completion_tokens\":%llu,"
                       "\"cache_hit_pct\":%.1f,\"decode_tok_s\":%.1f,\"ttft_ms\":%.1f}",
                       (unsigned long long)st->prompt_tokens, (unsigned long long)st->cached_tokens,
                       (unsigned long long)st->completion_tokens, st->cache_hit_pct,
                       st->decode_tok_s, st->ttft_ms);
        }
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
    const char *cwd_opt = bs_cli_flag_val(argc - 1, argv + 1, "-C", "--cwd");
    char cwd[PATH_MAX];
    if (cwd_opt && chdir(cwd_opt) != 0) { perror("bscode: chdir"); return 2; }
    if (!getcwd(cwd, sizeof(cwd))) snprintf(cwd, sizeof(cwd), ".");

    /* Fast path before loading config if --version / --help / completions */
    if (argc >= 2 && (!strcmp(argv[1], "-v") || !strcmp(argv[1], "--version"))) { printf("%s %s\n", BS_NAME, BS_VERSION); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help"))) { print_help(); return 0; }
    if (argc >= 2 && (!strcmp(argv[1], "version") || !strcmp(argv[1], "about"))) return bs_cli_cmd_version(argc - 2, argv + 2);
    if (argc >= 2 && !strcmp(argv[1], "credits")) { char *a[] = { "--credits" }; return bs_cli_cmd_version(1, a); }
    if (argc >= 2 && !strcmp(argv[1], "completions")) return bs_cli_cmd_completions(argc - 2, argv + 2);

    int sub_rc = 0;
    if (bs_cli_try_subcmd(argc, argv, cwd, &sub_rc)) return sub_rc;

    /* Top-level TUI / Headless run */
    BsConfig cfg; config_init_defaults(&cfg); config_load(&cfg, cwd, true);
    bool headless = false, allow_declines = false, cont_latest = false, no_session = false;
    bool no_alt = false, no_mouse = false, ascii = false, dis_web = false, explicit_yolo = false;
    const char *fmt = "plain", *prompt_file = NULL, *resume_q = NULL, *trace_out = NULL;
    const char *rules_extra = NULL, *tools_csv = NULL, *dis_tools_csv = NULL;
    const char *wt_name = NULL, *wt_ref = NULL; bool use_wt = false;
    ImageAttachment imgs[64]; size_t n_imgs = 0;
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
                  !strcmp(opt, "-i") || !strcmp(opt, "--image") ||
                  !strcmp(opt, "--pdf") || !strcmp(opt, "--file")) && (eq_val || i + 1 < argc)) {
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
            else if (!strcmp(opt, "--allow")) { cfg.allow_rules = (char **)bs_cli_realloc(cfg.allow_rules, (cfg.n_allow_rules + 1) * sizeof(char *)); cfg.allow_rules[cfg.n_allow_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--deny")) { cfg.deny_rules = (char **)bs_cli_realloc(cfg.deny_rules, (cfg.n_deny_rules + 1) * sizeof(char *)); cfg.deny_rules[cfg.n_deny_rules++] = bs_strdup(v); }
            else if (!strcmp(opt, "--tools")) tools_csv = v;
            else if (!strcmp(opt, "--disallowed-tools") || !strcmp(opt, "--disallowedTools")) dis_tools_csv = v;
            else if (!strcmp(opt, "--rules") || !strcmp(opt, "--append-system-prompt")) rules_extra = v;
            else if (!strcmp(opt, "-i") || !strcmp(opt, "--image") || !strcmp(opt, "--pdf") || !strcmp(opt, "--file")) {
                char err[256];
                if (n_imgs < 64 && load_image_attachment(v, &imgs[n_imgs], err, sizeof(err)) != 0) {
                    fprintf(stderr, "bscode: %s\n", err); buf_free(&prompt); free_cfg_exit(&cfg, 2);
                }
                if (n_imgs < 64) n_imgs++;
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
                if (sess.last_stats.has_stats) {
                    Json *js = json_new_obj(&a);
                    json_obj_set(&a, js, "prompt_tokens", json_new_num(&a, (double)sess.last_stats.prompt_tokens));
                    json_obj_set(&a, js, "cached_tokens", json_new_num(&a, (double)sess.last_stats.cached_tokens));
                    json_obj_set(&a, js, "completion_tokens", json_new_num(&a, (double)sess.last_stats.completion_tokens));
                    json_obj_set(&a, js, "cache_hit_pct", json_new_num(&a, sess.last_stats.cache_hit_pct));
                    json_obj_set(&a, js, "decode_tok_s", json_new_num(&a, sess.last_stats.decode_tok_s));
                    json_obj_set(&a, js, "avg_tok_s", json_new_num(&a, sess.avg_tok_s));
                    json_obj_set(&a, o, "stats", js);
                }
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
