#include "tools_int.h"

typedef struct {
    pid_t pid;
    int in_fd;
    int out_fd;
    uint64_t next_id;
    char cwd[PATH_MAX];
    ptc_tool_dispatch_fn cb;
    void *cb_ctx;
    Buf rx;
} PtcRunner;

static const char PTC_WORKER_PY[] =
    "import ast,asyncio,contextlib,io,json,sys,threading,traceback\n_in,_out,_lk=sys.stdin,sys.stdout,threading.Lock()\n"
    "class ToolCallError(Exception):\n def __init__(s,t,m): super().__init__(m); s.toolName=s.tool_name=t; s.message=m\n"
    "def _send(o):\n with _lk: _out.write(json.dumps(o,default=str)+'\\n'); _out.flush()\n"
    "def _args(a,k):\n if len(a)==1 and not k: return a[0]\n if not a and k: return k\n if not a and not k: return {}\n if len(a)==1 and isinstance(a[0],dict): return {**a[0],**k}\n raise TypeError('dict or kwargs expected')\n"
    "def _comp(c):\n t=ast.parse(c,'<run_code>','exec')\n if not t.body: t.body=[ast.Pass()]\n elif isinstance(t.body[-1],ast.Expr): t.body[-1]=ast.Return(value=t.body[-1].value)\n m=ast.parse('async def __f__(tools,ToolCallError,asyncio):\\n pass\\n',mode='exec'); m.body[0].body=t.body; ast.fix_missing_locations(m); ns={}; exec(compile(m,'<run_code>','exec'),ns,ns); return ns['__f__']\n"
    "async def _main():\n loop,q,pend,st=asyncio.get_running_loop(),asyncio.Queue(),{},{'q':0,'c':0,'m':0}\n def _rd():\n  for r in _in:\n   s=r.strip()\n   if not s: continue\n   try: m=json.loads(s)\n   except Exception: continue\n   i=m.get('id')\n   if i is not None and i in pend: f,tn=pend.pop(i); loop.call_soon_threadsafe(lambda f=f,m=m,tn=tn: None if f.done() else (f.set_exception(ToolCallError(tn,m['error'].get('message','err') if isinstance(m['error'],dict) else str(m['error']))) if m.get('error') is not None else f.set_result(m.get('result'))))\n   else: loop.call_soon_threadsafe(q.put_nowait,m)\n  loop.call_soon_threadsafe(q.put_nowait,None)\n threading.Thread(target=_rd,daemon=True).start()\n class _T:\n  def _call(s,n):\n   async def _fn(*a,**k):\n    st['c']+=1\n    if st['m']>0 and st['c']>st['m']: raise ToolCallError(n,'limit exceeded')\n    st['q']+=1; cid=f'c{st[\"q\"]}'; f=loop.create_future(); pend[cid]=(f,n)\n    _send({'jsonrpc':'2.0','id':cid,'method':'tool/call','params':{'name':n,'arguments':_args(a,k)}}); return await f\n   return _fn\n  def __getattr__(s,n):\n   if n.startswith('__') and n.endswith('__'): raise AttributeError(n)\n   return s._call(n)\n  def __getitem__(s,n): return s._call(str(n))\n tools=_T()\n while (m:=await q.get()) is not None:\n  i,mt=m.get('id'),m.get('method')\n  if mt=='shutdown': _send({'jsonrpc':'2.0','id':i,'result':{'ok':True}}); break\n  if mt!='run': _send({'jsonrpc':'2.0','id':i,'error':{'code':-32601,'message':f'unknown {mt}'}}); continue\n  p=m.get('params') or {}; st['c']=0; st['m']=int(p.get('max_calls') or 0); ob,eb=io.StringIO(),io.StringIO()\n  try:\n   fn=_comp(p.get('code',''))\n   with contextlib.redirect_stdout(ob),contextlib.redirect_stderr(eb): v=await asyncio.wait_for(fn(tools,ToolCallError,asyncio),timeout=float(p.get('timeout_ms') or 30000)/1000.0)\n   try: json.dumps(v); sv=v\n   except TypeError: sv=str(v)\n   _send({'jsonrpc':'2.0','id':i,'result':{'ok':True,'value':sv,'stdout':ob.getvalue(),'stderr':eb.getvalue(),'calls':st['c']}})\n  except Exception: _send({'jsonrpc':'2.0','id':i,'result':{'ok':False,'value':None,'stdout':ob.getvalue(),'stderr':eb.getvalue(),'error':traceback.format_exc(),'calls':st['c']}})\nasyncio.run(_main())\n";

static int write_all_fd(int fd, const void *buf, size_t len) {
    const char *p = (const char *)buf;
    for (size_t off = 0; off < len; ) {
        ssize_t nw = write(fd, p + off, len - off);
        if (nw > 0) off += (size_t)nw;
        else if (nw < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

static void ptc_kill_child(PtcRunner *r) {
    if (r->in_fd >= 0) { close(r->in_fd); r->in_fd = -1; }
    if (r->out_fd >= 0) { close(r->out_fd); r->out_fd = -1; }
    if (r->pid > 0) {
        kill(r->pid, SIGKILL);
        while (waitpid(r->pid, NULL, 0) < 0 && errno == EINTR) {}
        r->pid = -1;
    }
    buf_clear(&r->rx);
}

static int ptc_ensure_started(PtcRunner *r) {
    if (r->pid > 0) {
        int st = 0;
        if (waitpid(r->pid, &st, WNOHANG) == 0) return 0;
        ptc_kill_child(r);
    }
    char py[PATH_MAX];
    if (!find_in_path("python3", py, sizeof(py))) return -1;
    int ip[2], op[2];
    if (pipe(ip) != 0) return -1;
    if (pipe(op) != 0) { close(ip[0]); close(ip[1]); return -1; }
    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) {
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]);
        free_env_list(envp);
        return -1;
    }
    if (pid == 0) {
        dup2(ip[0], STDIN_FILENO);
        dup2(op[1], STDOUT_FILENO);
        int dn = open("/dev/null", O_WRONLY);
        if (dn >= 0) { dup2(dn, STDERR_FILENO); if (dn > STDERR_FILENO) close(dn); }
        close(ip[0]); close(ip[1]); close(op[0]); close(op[1]);
        if (r->cwd[0] && chdir(r->cwd) != 0) {}
        char *av[] = { py, (char *)"-u", (char *)"-c", (char *)PTC_WORKER_PY, NULL };
        execve(py, av, envp);
        _exit(127);
    }
    free_env_list(envp);
    close(ip[0]); close(op[1]);
    fcntl(ip[1], F_SETFD, FD_CLOEXEC);
    fcntl(op[0], F_SETFD, FD_CLOEXEC);
    int fl = fcntl(op[0], F_GETFL, 0);
    if (fl >= 0) fcntl(op[0], F_SETFL, fl | O_NONBLOCK);
    r->pid = pid;
    r->in_fd = ip[1];
    r->out_fd = op[0];
    return 0;
}

void *ptc_start(const char *cwd, ptc_tool_dispatch_fn cb, void *cb_ctx) {
    PtcRunner *r = (PtcRunner *)calloc(1, sizeof(PtcRunner));
    if (!r) abort();
    r->pid = -1; r->in_fd = -1; r->out_fd = -1;
    r->next_id = 1; r->cb = cb; r->cb_ctx = cb_ctx;
    if (cwd && cwd[0]) snprintf(r->cwd, sizeof(r->cwd), "%s", cwd);
    buf_init(&r->rx);
    return r;
}

void ptc_stop(void *runner) {
    PtcRunner *r = (PtcRunner *)runner;
    if (!r) return;
    if (r->pid > 0 && r->in_fd >= 0) {
        char bye[128];
        int n = snprintf(bye, sizeof(bye), "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"shutdown\"}\n",
                         (unsigned long long)r->next_id++);
        if (n > 0) (void)write_all_fd(r->in_fd, bye, (size_t)n);
        close(r->in_fd);
        r->in_fd = -1;
        struct pollfd pfd = { r->out_fd, POLLIN, 0 };
        (void)poll(&pfd, 1, 200);
    }
    ptc_kill_child(r);
    buf_free(&r->rx);
    free(r);
}

static int clamp_ptc_timeout(int64_t raw_tmo) {
    if (raw_tmo <= 0) return PTC_DEF_TIMEOUT_MS;
    if (raw_tmo < 100) return 100;
    if (raw_tmo > 3600000) return 3600000;
    return (int)raw_tmo;
}

int ptc_run(void *runner, const char *code, int timeout_ms, Buf *out) {
    PtcRunner *r = (PtcRunner *)runner;
    if (!r || !code || !out) return -1;
    if (ptc_ensure_started(r) != 0) { buf_puts(out, "PTC python3 unavailable"); return -1; }
    int tmo = clamp_ptc_timeout((int64_t)timeout_ms);
    uint64_t rid = r->next_id++;
    Buf req; buf_init(&req);
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"run\",\"params\":{\"code\":",
               (unsigned long long)rid);
    tools_jstr_n(&req, code, strlen(code));
    buf_printf(&req, ",\"timeout_ms\":%d,\"max_calls\":%d}}\n", tmo, PTC_MAX_CALLS);
    int wrc = write_all_fd(r->in_fd, req.data, req.len);
    buf_free(&req);
    if (wrc != 0) { ptc_kill_child(r); buf_puts(out, "PTC write failed"); return -1; }

    uint64_t deadline = now_ms() + (uint64_t)tmo + 2000;
    for (;;) {
        char *nl = r->rx.data ? (char *)memchr(r->rx.data, '\n', r->rx.len) : NULL;
        if (!nl) {
            uint64_t cur = now_ms();
            if (cur >= deadline) { ptc_kill_child(r); buf_puts(out, "PTC timed out"); return -1; }
            uint64_t rem = deadline - cur;
            int poll_ms = (rem > 3600000ULL) ? 3600000 : (int)rem;
            struct pollfd pfd = { r->out_fd, POLLIN, 0 };
            int pr = poll(&pfd, 1, poll_ms);
            if (pr < 0) { if (errno == EINTR) continue; ptc_kill_child(r); return -1; }
            if (!pr) continue;
            char tmp[4096];
            ssize_t nr = read(r->out_fd, tmp, sizeof(tmp));
            if (nr > 0) buf_push(&r->rx, tmp, (size_t)nr);
            else if (!nr || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                ptc_kill_child(r);
                buf_puts(out, "PTC worker exited");
                return -1;
            }
            continue;
        }
        size_t llen = (size_t)(nl - r->rx.data);
        Arena a; arena_init(&a, 8192);
        Json *msg = json_parse(&a, r->rx.data, llen, NULL, 0);
        memmove(r->rx.data, nl + 1, r->rx.len - (llen + 1));
        r->rx.len -= (llen + 1);
        if (!msg) { arena_free(&a); continue; }

        const char *mt = json_str(msg, "method", NULL);
        if (mt && !strcmp(mt, "tool/call")) {
            Json *cid = json_get(msg, "id"), *prm = json_get(msg, "params"), *ta = json_get(prm, "arguments");
            Buf ab, tb, resp;
            buf_init(&ab); buf_init(&tb); buf_init(&resp);
            if (ta) json_write(&ab, ta);
            else buf_puts(&ab, "{}");
            int trc = r->cb ? r->cb(json_str(prm, "name", ""), ab.data, &tb, r->cb_ctx) : -1;
            buf_puts(&resp, "{\"jsonrpc\":\"2.0\",\"id\":");
            if (cid) json_write(&resp, cid);
            else buf_puts(&resp, "null");
            if (!trc) {
                buf_puts(&resp, ",\"result\":");
                tools_jstr_n(&resp, tb.data ? tb.data : "", tb.len);
            } else {
                buf_puts(&resp, ",\"error\":{\"code\":-32000,\"message\":");
                tools_jstr_n(&resp, tb.data && tb.len ? tb.data : "tool error",
                             tb.data && tb.len ? tb.len : 10);
                buf_push_c(&resp, '}');
            }
            buf_puts(&resp, "}\n");
            int twrc = write_all_fd(r->in_fd, resp.data, resp.len);
            buf_free(&ab); buf_free(&tb); buf_free(&resp); arena_free(&a);
            if (twrc != 0) { ptc_kill_child(r); buf_puts(out, "PTC tool reply failed"); return -1; }
            continue;
        }
        if ((uint64_t)json_i64(msg, "id", -1) == rid) {
            Json *err = json_get(msg, "error"), *res = json_get(msg, "result");
            int rc = -1;
            if (err) buf_puts(out, json_str(err, "message", "PTC error"));
            else if (res) {
                const char *so = json_str(res, "stdout", ""), *se = json_str(res, "stderr", "");
                if (so[0]) buf_printf(out, "%s\n", so);
                if (se[0]) buf_printf(out, "[stderr]\n%s\n", se);
                if (json_bool(res, "ok", false)) {
                    Json *v = json_get(res, "value");
                    if (v && v->kind != J_NULL) {
                        if (v->kind == J_STR) buf_puts(out, v->u.str.s);
                        else json_write(out, v);
                    }
                } else {
                    buf_puts(out, json_str(res, "error", "run_code failed"));
                }
                if (!out->len) buf_puts(out, "(run_code completed with no output)");
                rc = 0;
            } else {
                buf_puts(out, "PTC missing result");
            }
            arena_free(&a);
            return rc;
        }
        arena_free(&a);
    }
}

static int ptc_builtin_dispatch(const char *name, const char *args_json, Buf *out, void *vctx) {
    if (!strcmp(name, "run_code")) { buf_puts(out, "nested run_code is not allowed"); return -1; }
    bool declined = false;
    return run_builtin_tool((ToolContext *)vctx, name, args_json, out, &declined);
}

int tools_run_code(ToolContext *ctx, const Json *args, Buf *out) {
    const char *code = json_str(args, "code", NULL);
    if (!code || !code[0]) { buf_puts(out, "run_code requires code"); return -1; }
    int tmo = clamp_ptc_timeout(json_i64(args, "timeout_ms", PTC_DEF_TIMEOUT_MS));
    if (!ctx->ptc_runner) ctx->ptc_runner = ptc_start(ctx->cwd, ptc_builtin_dispatch, ctx);
    return ptc_run(ctx->ptc_runner, code, tmo, out);
}

static int run_git(const char *cwd, char *const argv[], Buf *out) {
    int pfd[2];
    if (pipe(pfd) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO); dup2(pfd[1], STDERR_FILENO);
        close(pfd[0]); close(pfd[1]);
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        execvp("git", argv);
        _exit(127);
    }
    close(pfd[1]);
    buf_clear(out);
    char tmp[1024];
    ssize_t nr;
    while ((nr = read(pfd[0], tmp, sizeof(tmp))) > 0) buf_push(out, tmp, (size_t)nr);
    close(pfd[0]);
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static void worktree_base_dir(const char *root, char *out, size_t cap) {
    char copy[PATH_MAX];
    snprintf(copy, sizeof(copy), "%s", root);
    char *sl = strrchr(copy, '/');
    const char *rn = (sl && sl[1]) ? sl + 1 : "repo";
    Buf b; buf_init(&b);
    if (sl && sl != copy) { *sl = '\0'; buf_printf(&b, "%s/%s-worktrees", copy, rn); }
    else buf_printf(&b, "%s-worktrees", root);
    snprintf(out, cap, "%s", b.data ? b.data : "");
    buf_free(&b);
}

static int git_wt_rm(const char *root, const char *target, bool force, Buf *out) {
    char *av[6];
    int k = 0;
    av[k++] = (char *)"git"; av[k++] = (char *)"worktree"; av[k++] = (char *)"remove";
    if (force) av[k++] = (char *)"--force";
    av[k++] = (char *)target;
    av[k] = NULL;
    return run_git(root, av, out);
}

static int git_repo_root(char *root, size_t cap) {
    Buf out; buf_init(&out);
    char *rav0[] = { (char *)"git", (char *)"rev-parse", (char *)"--show-toplevel", NULL };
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
        char rnd[9]; gen_random_hex(4, rnd);
        snprintf(slug, sizeof(slug), "bs-%s", rnd);
    }
    for (size_t i = 0; slug[i]; i++) {
        if (!isalnum((unsigned char)slug[i]) && slug[i] != '-' && slug[i] != '_') {
            fprintf(stderr, "invalid worktree name: %s\n", slug);
            return -1;
        }
    }
    worktree_base_dir(root, base, sizeof(base));
    ensure_dir_p(base, 0755);
    if (!tools_path_join2(dir, sizeof(dir), base, slug)) return -1;
    snprintf(branch, sizeof(branch), "bs/%s", slug);
    const char *use_ref = (ref && ref[0]) ? ref : "HEAD";
    Buf out; buf_init(&out);
    char *av[] = { (char *)"git", (char *)"worktree", (char *)"add", (char *)"-b",
                   branch, dir, (char *)use_ref, NULL };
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
    const char *op = (argc > 0) ? argv[0] : "list";
    char root[PATH_MAX] = "";
    Buf out; buf_init(&out);
    if (git_repo_root(root, sizeof(root)) != 0) {
        fprintf(stderr, "%s: not inside a git repository\n", BS_COMMAND);
        buf_free(&out);
        return 1;
    }
    int rc = 0;
    if (!strcmp(op, "list") || !strcmp(op, "show")) {
        char *av[] = { (char *)"git", (char *)"worktree", (char *)"list", (char *)"--porcelain", NULL };
        if (run_git(root, av, &out) != 0) {
            fprintf(stderr, "%s\n", out.data ? out.data : "git failed");
            rc = 1;
        } else if (out.data) {
            char wp[PATH_MAX] = "", hd[64] = "", br[128] = "";
            for (char *p = out.data; ; ) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                if (!p[0] && wp[0]) {
                    printf("%-40s %-18s %s\n", wp, br, hd);
                    wp[0] = hd[0] = br[0] = '\0';
                } else if (!strncmp(p, "worktree ", 9)) snprintf(wp, sizeof(wp), "%s", p + 9);
                else if (!strncmp(p, "HEAD ", 5)) snprintf(hd, sizeof(hd), "%s", p + 5);
                else if (!strncmp(p, "branch ", 7)) {
                    snprintf(br, sizeof(br), "%s", !strncmp(p + 7, "refs/heads/", 11) ? p + 18 : p + 7);
                }
                if (!nl) break;
                p = nl + 1;
            }
            if (wp[0]) printf("%-40s %-18s %s\n", wp, br, hd);
        }
    } else if (!strcmp(op, "create")) {
        const char *name = NULL, *ref = "HEAD";
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--worktree-ref") && i + 1 < argc) ref = argv[++i];
            else if (argv[i][0] != '-' && !name) name = argv[i];
        }
        char dir[PATH_MAX], branch[160];
        if (worktree_create_in_root(root, name, ref, dir, sizeof(dir), branch, sizeof(branch)) != 0) rc = 1;
        else printf("%s (%s)\n", dir, branch);
    } else if (!strcmp(op, "rm") || !strcmp(op, "remove")) {
        const char *target = NULL;
        bool force = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = true;
            else if (!target) target = argv[i];
        }
        if (!target) { fprintf(stderr, "usage: worktree rm <target> [-f]\n"); buf_free(&out); return 1; }
        if (git_wt_rm(root, target, force, &out) != 0) {
            fprintf(stderr, "%s\n", out.data ? out.data : "remove failed");
            rc = 1;
        } else {
            printf("removed worktree %s\n", target);
        }
    } else if (!strcmp(op, "gc") || !strcmp(op, "prune")) {
        long max_age = 168;
        bool dry = false, force = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--max-age") && i + 1 < argc) max_age = strtol(argv[++i], NULL, 10);
            else if (!strcmp(argv[i], "--dry-run")) dry = true;
            else if (!strcmp(argv[i], "-f") || !strcmp(argv[i], "--force")) force = true;
        }
        char base[PATH_MAX];
        worktree_base_dir(root, base, sizeof(base));
        size_t blen = strlen(base), pruned = 0;
        time_t cutoff = time(NULL) - (time_t)(max_age * 3600);
        char *lav[] = { (char *)"git", (char *)"worktree", (char *)"list", (char *)"--porcelain", NULL };
        if (run_git(root, lav, &out) == 0 && out.data) {
            for (char *p = out.data; ; ) {
                char *nl = strchr(p, '\n');
                if (nl) *nl = '\0';
                if (!strncmp(p, "worktree ", 9)) {
                    const char *wp = p + 9;
                    struct stat st;
                    if (!strncmp(wp, base, blen) && wp[blen] == '/' &&
                        (max_age == 0 || (stat(wp, &st) == 0 ? st.st_mtime : 0) < cutoff)) {
                        if (dry) { printf("would prune %s\n", wp); pruned++; }
                        else {
                            Buf rb; buf_init(&rb);
                            if (git_wt_rm(root, wp, force, &rb) == 0) pruned++;
                            buf_free(&rb);
                        }
                    }
                }
                if (!nl) break;
                p = nl + 1;
            }
        }
        if (!dry) {
            char *pav[] = { (char *)"git", (char *)"worktree", (char *)"prune", NULL };
            run_git(root, pav, &out);
        }
        printf("pruned %zu worktree(s)\n", pruned);
    } else {
        fprintf(stderr, "unknown worktree subcommand %s\n", op);
        rc = 1;
    }
    buf_free(&out);
    return rc;
}
