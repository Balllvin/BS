#include "bs_agent.h"

extern int bs_sandbox_wrap_argv(char *const inner_argv[], const char *work_cwd, SandboxPreset sandbox,
                                bool allow_net, const HiddenPaths *hp, char ***out_argv, Buf *out);
typedef struct {
    pid_t pid; int in_fd, out_fd, err_fd; uint64_t next_id; char cwd[PATH_MAX];
    ptc_tool_dispatch_fn cb; void *cb_ctx; Buf rx, err_rx;
    SandboxPreset sandbox; bool allow_net, has_state, state_lost;
} PtcRunner;

static const char PTC_WORKER_PY[] =
    "import ast,asyncio,contextlib,inspect as _insp,json,sys,threading,traceback\n"
    "_in,_out,_lk,_CAP=sys.stdin,sys.stdout,threading.Lock(),65536\n"
    "class ToolCallError(Exception):\n def __init__(s,t,m): super().__init__(m); s.toolName=s.tool_name=t; s.message=m\n"
    "class _Cap:\n def __init__(s,lim=_CAP): s.lim=lim; s.n=0; s.buf=[]; s.trunc=False\n"
    " def write(s,x):\n  x=str(x)\n  if not x: return 0\n  b=len(x.encode('utf-8','replace'))\n"
    "  if s.n>=s.lim: s.trunc=True; return len(x)\n"
    "  if s.n+b<=s.lim: s.buf.append(x); s.n+=b\n"
    "  else: k=x.encode('utf-8','replace')[:s.lim-s.n].decode('utf-8','ignore'); s.buf.append(k); s.n=s.lim; s.trunc=True\n"
    "  return len(x)\n"
    " def flush(s): pass\n def getvalue(s): return ''.join(s.buf)\n"
    "def _send(o):\n with _lk: _out.write(json.dumps(o,default=str)+'\\n'); _out.flush()\n"
    "def _fmt(v):\n if isinstance(v,str): return v\n if isinstance(v,(dict,list,tuple)):\n  try: return json.dumps(v,indent=2,ensure_ascii=False,default=str)\n  except Exception: pass\n return str(v)\n"
    "def _inspect(*vs): print(' '.join(_fmt(v) for v in vs))\n"
    "def _args(a,k):\n if len(a)==1 and not k: return a[0]\n if not a and k: return k\n if not a and not k: return {}\n if len(a)==1 and isinstance(a[0],dict): return {**a[0],**k}\n raise TypeError('dict or kwargs expected')\n"
    "def _blk(n):\n return [getattr(n,c,()) for c in ('body','orelse','finalbody')]+[h.body for h in getattr(n,'handlers',())]+[c.body for c in getattr(n,'cases',())]\n"
    "def _has_ret(st):\n for n in st:\n  if isinstance(n,ast.Return): return True\n  if isinstance(n,(ast.If,ast.For,ast.AsyncFor,ast.While,ast.With,ast.AsyncWith,ast.Try)) or (hasattr(ast,'TryStar') and isinstance(n,ast.TryStar)) or (hasattr(ast,'Match') and isinstance(n,ast.Match)):\n   if any(_has_ret(b) for b in _blk(n)): return True\n return False\n"
    "def _tglob(st):\n gs=set()\n def add(t):\n  if isinstance(t,ast.Name) and not (t.id.startswith('__') and t.id.endswith('__')): gs.add(t.id)\n  elif isinstance(t,(ast.Tuple,ast.List)):\n   for e in t.elts: add(e)\n  elif isinstance(t,ast.Starred): add(t.value)\n"
    " def walk(ss):\n  for n in ss:\n   if isinstance(n,ast.Assign): [add(t) for t in n.targets]\n   elif isinstance(n,(ast.AnnAssign,ast.AugAssign)): add(n.target)\n"
    "   elif isinstance(n,(ast.FunctionDef,ast.AsyncFunctionDef,ast.ClassDef)): gs.add(n.name)\n   elif isinstance(n,(ast.Import,ast.ImportFrom)): [gs.add(a.asname or a.name.split('.')[0]) for a in n.names if (a.asname or a.name.split('.')[0])!='*']\n"
    "   elif isinstance(n,(ast.For,ast.AsyncFor)): add(n.target); walk(n.body); walk(n.orelse)\n   elif isinstance(n,(ast.With,ast.AsyncWith)): [add(it.optional_vars) for it in n.items if it.optional_vars]; walk(n.body)\n"
    "   elif isinstance(n,(ast.If,ast.While,ast.Try)) or (hasattr(ast,'TryStar') and isinstance(n,ast.TryStar)):\n    [walk(b) for b in _blk(n)]\n    for h in getattr(n,'handlers',()):\n     if h.name: gs.add(h.name)\n"
    " walk(st); return sorted(gs)\n"
    "async def _exec_code(code,ns):\n t=ast.parse(code,'<run_code>','exec')\n if not t.body: return None\n"
    " if _has_ret(t.body):\n  gs=_tglob(t.body); m=ast.parse('async def __ptc_f__():\\n pass\\n',mode='exec'); m.body[0].body=([ast.Global(names=gs)] if gs else [])+t.body; ast.fix_missing_locations(m)\n"
    "  exec(compile(m,'<run_code>','exec'),ns,ns); return await ns.pop('__ptc_f__')()\n"
    " hv=isinstance(t.body[-1],ast.Expr)\n if hv: t.body[-1]=ast.Assign([ast.Name('__ptc_val__',ast.Store())],t.body[-1].value)\n"
    " ast.fix_missing_locations(t); co=compile(t,'<run_code>','exec',flags=ast.PyCF_ALLOW_TOP_LEVEL_AWAIT); ns.pop('__ptc_val__',None)\n"
    " r=eval(co,ns,ns)\n if _insp.isawaitable(r): await r\n return ns.pop('__ptc_val__',None) if hv else None\n"
    "async def _main():\n loop,q,pend,st,bg=asyncio.get_running_loop(),asyncio.Queue(),{},{'q':0,'c':0,'m':0,'rid':None,'task':None,'ab':None,'bgt':False,'bgb':0},[]\n"
    " def _ex(lp,cx):\n  try:\n   ex=cx.get('exception'); mg=cx.get('message','unhandled async error')\n   tx=''.join(traceback.format_exception(type(ex),ex,ex.__traceback__)).strip() if ex else str(mg)\n   rem=4096-st['bgb']-32\n   if rem<=16: st['bgt']=True; return\n   ln=f'[background async error] {tx}'\n   if len(json.dumps(ln))+2>rem: st['bgt']=True; ln=ln[:max(0,rem-6)]+'...'\n   while len(json.dumps(ln))+2>rem and len(ln)>16: ln=ln[:len(ln)-16]+'...'\n   st['bgb']+=len(json.dumps(ln))+2; bg.append(ln)\n  except Exception: pass\n"
    " def _dr():\n  tr=st['bgt']; st['bgt']=False; st['bgb']=0\n  if not bg: return '',tr\n  r='\\n'.join(bg); bg.clear(); return r,tr\n"
    " loop.set_exception_handler(_ex)\n"
    " def _rd():\n  for r in _in:\n   s=r.strip()\n   if not s: continue\n   try: m=json.loads(s)\n   except Exception: continue\n   i=m.get('id')\n   if i is not None and i in pend:\n    _,f,tn=pend.pop(i)\n    loop.call_soon_threadsafe(lambda f=f,m=m,tn=tn: None if f.done() else (f.set_exception(ToolCallError(tn,m['error'].get('message','err') if isinstance(m['error'],dict) else str(m['error']))) if m.get('error') is not None else f.set_result(m.get('result'))))\n   else: loop.call_soon_threadsafe(q.put_nowait,m)\n  loop.call_soon_threadsafe(q.put_nowait,None)\n"
    " threading.Thread(target=_rd,daemon=True).start()\n"
    " class _T:\n  def __init__(s,rid): s._rid=rid\n"
    "  def _call(s,n):\n   async def _fn(*a,**k):\n    if st['rid']!=s._rid: raise ToolCallError(n,'evaluation ended')\n    if st['ab']: raise ToolCallError(n,st['ab'])\n    st['c']+=1\n    if st['m']>0 and st['c']>st['m']:\n     st['ab']=f\"tool call limit exceeded ({st['m']})\"; tk=st['task']\n     if tk and not tk.done(): tk.cancel()\n     raise ToolCallError(n,st['ab'])\n    st['q']+=1; cid=f'c{st[\"q\"]}'; f=loop.create_future(); pend[cid]=(s._rid,f,n)\n    _send({'jsonrpc':'2.0','id':cid,'method':'tool/call','params':{'run_id':s._rid,'name':n,'arguments':_args(a,k)}}); return await f\n   return _fn\n"
    "  def __getattr__(s,n):\n   if n.startswith('__') and n.endswith('__'): raise AttributeError(n)\n   return s._call(n)\n  def __getitem__(s,n): return s._call(str(n))\n"
    " ns={'__name__':'__ptc__','ToolCallError':ToolCallError,'asyncio':asyncio,'inspect':_inspect}\n"
    " while (m:=await q.get()) is not None:\n  i,mt=m.get('id'),m.get('method')\n  if mt=='shutdown': _send({'jsonrpc':'2.0','id':i,'result':{'ok':True}}); break\n  if mt!='run': _send({'jsonrpc':'2.0','id':i,'error':{'code':-32601,'message':f'unknown {mt}'}}); continue\n"
    "  p=m.get('params') or {}; st['c']=0; st['m']=int(p.get('max_calls') or 0); st['rid']=i; st['ab']=None\n"
    "  ob,eb=_Cap(),_Cap(); ns['tools']=_T(i); ns['ToolCallError']=ToolCallError; ns['asyncio']=asyncio; ns['inspect']=_inspect\n"
    "  ok,sv,err_tx,rst=False,None,'',False\n"
    "  try:\n   tk=asyncio.create_task(_exec_code(p.get('code',''),ns)); st['task']=tk\n"
    "   with contextlib.redirect_stdout(ob),contextlib.redirect_stderr(eb): v=await asyncio.wait_for(tk,timeout=float(p.get('timeout_ms') or 120000)/1000.0)\n"
    "   if st['ab']: err_tx,rst=st['ab'],True\n"
    "   else:\n    ok=True\n    try: json.dumps(v); sv=v\n    except TypeError: sv=str(v)\n"
    "  except asyncio.TimeoutError: err_tx,rst=(st['ab'] or 'PTC timed out'),True\n"
    "  except asyncio.CancelledError: err_tx,rst=(st['ab'] or 'PTC cancelled'),bool(st['ab'])\n"
    "  except Exception: err_tx=(st['ab'] if st['ab'] else traceback.format_exc()); rst=bool(st['ab'])\n"
    "  finally:\n   st['rid']=None; st['task']=None\n"
    "   for k in [k for k,val in pend.items() if val[0]==i]:\n    _,f,_=pend.pop(k)\n    if not f.done(): f.cancel()\n"
    "  bge,bgt=_dr(); _send({'jsonrpc':'2.0','id':i,'result':{'ok':ok,'value':sv,'stdout':ob.getvalue(),'stderr':eb.getvalue(),'bg_errors':bge,'output_truncated':bool(ob.trunc or eb.trunc or bgt),'reset':rst,'error':err_tx,'calls':st['c']}})\n"
    "asyncio.run(_main())\n";

static void ptc_drain_err(PtcRunner *r) {
    if (r->err_fd < 0) return;
    for (;;) {
        char tmp[1024];
        ssize_t nr = read(r->err_fd, tmp, sizeof(tmp));
        if (nr > 0) { buf_push(&r->err_rx, tmp, (size_t)nr); if (r->err_rx.len > 4096) buf_consume(&r->err_rx, r->err_rx.len - 4096); }
        else if (!nr || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) { close(r->err_fd); r->err_fd = -1; break; }
        else if (errno != EINTR) break;
    }
}

static void ptc_kill_child(PtcRunner *r) {
    if (r->in_fd >= 0) { close(r->in_fd); r->in_fd = -1; }
    if (r->out_fd >= 0) { close(r->out_fd); r->out_fd = -1; }
    if (r->err_fd >= 0) { close(r->err_fd); r->err_fd = -1; }
    if (r->pid > 0) { kill(-r->pid, SIGKILL); while (waitpid(r->pid, NULL, 0) < 0 && errno == EINTR) {} r->pid = -1; }
    buf_clear(&r->rx); buf_clear(&r->err_rx);
}

static int ptc_ensure_started(PtcRunner *r) {
    if (r->pid > 0) {
        int st = 0;
        if (waitpid(r->pid, &st, WNOHANG) == 0) return 0;
        ptc_kill_child(r);
    }
    char py[PATH_MAX];
    if (!find_in_path("python3", py, sizeof(py))) return -1;
    int ip[2], op[2], ep[2];
    if (pipe(ip) != 0) return -1;
    if (pipe(op) != 0) { close(ip[0]); close(ip[1]); return -1; }
    if (pipe(ep) != 0) { close(ip[0]); close(ip[1]); close(op[0]); close(op[1]); return -1; }
    int pf_all[6] = { ip[0], ip[1], op[0], op[1], ep[0], ep[1] };
    for (int i = 0; i < 6; i++) (void)fcntl(pf_all[i], F_SETFD, FD_CLOEXEC);
    char *const inner[] = { py, (char *)"-u", (char *)"-c", (char *)PTC_WORKER_PY, NULL }, **wargv = NULL;
    HiddenPaths hp = { 0 }; if (r->sandbox != SANDBOX_DANGER_FULL_ACCESS) hidden_paths_build(r->cwd[0] ? r->cwd : ".", &hp);
    int wrc = bs_sandbox_wrap_argv(inner, r->cwd[0] ? r->cwd : ".", r->sandbox, r->allow_net, &hp, &wargv, NULL);
    hidden_paths_free(&hp);
    if (wrc != 0) { for (int i = 0; i < 6; i++) close(pf_all[i]); return -1; }
    char **envp = build_sanitized_env();
    pid_t pid = fork();
    if (pid < 0) { for (int i = 0; i < 6; i++) close(pf_all[i]); bs_free_env(wargv); free_env_list(envp); return -1; }
    if (pid == 0) {
        (void)setpgid(0, 0); signal(SIGPIPE, SIG_DFL);
        dup2(ip[0], STDIN_FILENO); dup2(op[1], STDOUT_FILENO); dup2(ep[1], STDERR_FILENO);
        for (int i = 0; i < 6; i++) close(pf_all[i]);
        if (r->cwd[0] && chdir(r->cwd) != 0) {}
        execve(wargv[0], wargv, envp); _exit(127);
    }
    (void)setpgid(pid, pid); bs_free_env(wargv); free_env_list(envp);
    close(ip[0]); close(op[1]); close(ep[1]);
    int fl = fcntl(op[0], F_GETFL, 0); if (fl >= 0) fcntl(op[0], F_SETFL, fl | O_NONBLOCK);
    fl = fcntl(ep[0], F_GETFL, 0); if (fl >= 0) fcntl(ep[0], F_SETFL, fl | O_NONBLOCK);
    r->pid = pid; r->in_fd = ip[1]; r->out_fd = op[0]; r->err_fd = ep[0];
    return 0;
}

void *ptc_start(const char *cwd, ptc_tool_dispatch_fn cb, void *cb_ctx) {
    PtcRunner *r = (PtcRunner *)calloc(1, sizeof(PtcRunner));
    if (!r) abort();
    r->pid = -1; r->in_fd = -1; r->out_fd = -1; r->err_fd = -1;
    r->next_id = 1; r->cb = cb; r->cb_ctx = cb_ctx;
    if (cwd && cwd[0]) snprintf(r->cwd, sizeof(r->cwd), "%s", cwd);
    buf_init(&r->rx); buf_init(&r->err_rx);
    return r;
}

const char *ptc_runner_cwd(const void *runner) { return runner ? ((const PtcRunner *)runner)->cwd : ""; }
bool ptc_runner_has_state(const void *runner) { return runner && ((const PtcRunner *)runner)->has_state; }
bool ptc_take_state_lost(ToolContext *ctx) { if (!ctx || !ctx->ptc_state_lost) return false; ctx->ptc_state_lost = false; return true; }

void ptc_stop(void *runner) {
    PtcRunner *r = (PtcRunner *)runner;
    if (!r) return;
    if (r->pid > 0 && r->in_fd >= 0) {
        char bye[128];
        int n = snprintf(bye, sizeof(bye), "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"shutdown\"}\n",
                         (unsigned long long)r->next_id++);
        if (n > 0) (void)bs_write_all_fd(r->in_fd, bye, (size_t)n);
        close(r->in_fd); r->in_fd = -1;
        struct pollfd pfd = { r->out_fd, POLLIN, 0 };
        (void)poll(&pfd, 1, 200);
    }
    ptc_kill_child(r);
    buf_free(&r->rx); buf_free(&r->err_rx);
    free(r);
}

static int clamp_ptc_timeout(int64_t raw_tmo) { return raw_tmo <= 0 ? PTC_DEF_TIMEOUT_MS : raw_tmo < 100 ? 100 : raw_tmo > 3600000 ? 3600000 : (int)raw_tmo; }
static int ptc_max_calls(int tmo, int req) {
    if (req > 0) return req;
    int64_t sc = ((int64_t)tmo * PTC_CALLS_PER_MIN) / 60000;
    return sc < PTC_MAX_CALLS ? PTC_MAX_CALLS : sc > 61440 ? 61440 : (int)sc;
}
static void ptc_fail_kill(PtcRunner *r) { if (r->has_state) r->state_lost = true; ptc_kill_child(r); }
int ptc_run_ex(void *runner, const char *code, int timeout_ms, int max_calls, volatile sig_atomic_t *cancel_flag, Buf *out) {
    PtcRunner *r = (PtcRunner *)runner;
    if (!r || !code || !out) return -1;
    if (cancel_flag && *cancel_flag) { buf_puts(out, "PTC cancelled"); return -1; }
    if (ptc_ensure_started(r) != 0) { buf_puts(out, "PTC python3 unavailable"); return -1; }
    ptc_drain_err(r); buf_clear(&r->err_rx);
    int tmo = clamp_ptc_timeout((int64_t)timeout_ms);
    uint64_t rid = r->next_id++;
    Buf req; buf_init(&req);
    buf_printf(&req, "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"method\":\"run\",\"params\":{\"code\":",
               (unsigned long long)rid);
    bs_jstr_n(&req, code, strlen(code));
    buf_printf(&req, ",\"timeout_ms\":%d,\"max_calls\":%d}}\n", tmo, ptc_max_calls(tmo, max_calls));
    int wrc = bs_write_all_fd(r->in_fd, req.data, req.len);
    buf_free(&req);
    if (wrc != 0) { ptc_fail_kill(r); buf_puts(out, "PTC write failed"); return -1; }
    r->has_state = true;
    uint64_t deadline = now_mono_ms() + (uint64_t)tmo + 2000;
    for (;;) {
        if (cancel_flag && *cancel_flag) { ptc_fail_kill(r); buf_puts(out, "PTC cancelled"); return -1; }
        char *nl = r->rx.data ? (char *)memchr(r->rx.data, '\n', r->rx.len) : NULL;
        if (!nl) {
            uint64_t cur = now_mono_ms();
            if (cur >= deadline) { ptc_fail_kill(r); buf_puts(out, "PTC timed out"); return -1; }
            uint64_t rem = deadline - cur;
            int poll_ms = (rem > 3600000ULL) ? 3600000 : (int)rem;
            if (cancel_flag && poll_ms > 50) poll_ms = 50;
            struct pollfd pfds[2] = { { r->out_fd, POLLIN, 0 }, { r->err_fd, POLLIN, 0 } };
            nfds_t nf = (r->err_fd >= 0) ? 2 : 1;
            int pr = poll(pfds, nf, poll_ms);
            if (pr < 0) {
                if (errno == EINTR) continue;
                int e = errno; ptc_fail_kill(r);
                buf_printf(out, "PTC poll failed: %s", strerror(e));
                return -1;
            }
            if (!pr) continue;
            if (nf == 2 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) ptc_drain_err(r);
            if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
                char tmp[4096]; ssize_t nr = read(r->out_fd, tmp, sizeof(tmp));
                if (nr > 0) {
                    if (r->rx.len + (size_t)nr > (16U * 1024U * 1024U)) { ptc_fail_kill(r); buf_puts(out, "PTC response exceeded 16 MiB"); return -1; }
                    buf_push(&r->rx, tmp, (size_t)nr);
                } else if (!nr || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
                    ptc_drain_err(r);
                    if (r->err_rx.len > 0) {
                        trim_ascii(r->err_rx.data);
                        if (r->err_rx.data[0]) buf_printf(out, "PTC worker exited: %s", r->err_rx.data);
                        else buf_puts(out, "PTC worker exited");
                    } else buf_puts(out, "PTC worker exited");
                    ptc_fail_kill(r);
                    return -1;
                }
            }
            continue;
        }
        size_t llen = (size_t)(nl - r->rx.data);
        Arena a; arena_init(&a, 8192);
        Json *msg = json_parse(&a, r->rx.data, llen, NULL, 0);
        buf_consume(&r->rx, llen + 1);
        if (!msg) { arena_free(&a); continue; }

        const char *mt = json_str(msg, "method", NULL);
        if (mt && !strcmp(mt, "tool/call")) {
            Json *cid = json_get(msg, "id"), *prm = json_get(msg, "params"), *ta = json_get(prm, "arguments");
            Buf ab, tb, resp;
            buf_init(&ab); buf_init(&tb); buf_init(&resp);
            if (ta) json_write(&ab, ta);
            else buf_puts(&ab, "{}");
            Json *prid = json_get(prm, "run_id");
            int trc = (!prid || json_i64(prm, "run_id", -1) != (int64_t)rid) ? (buf_puts(&tb, "evaluation ended"), -1)
                    : (r->cb ? r->cb(json_str(prm, "name", ""), ab.data, &tb, r->cb_ctx) : -1);
            buf_puts(&resp, "{\"jsonrpc\":\"2.0\",\"id\":");
            if (cid) json_write(&resp, cid);
            else buf_puts(&resp, "null");
            if (!trc) {
                buf_puts(&resp, ",\"result\":");
                bs_jstr_n(&resp, tb.data ? tb.data : "", tb.len);
            } else {
                buf_puts(&resp, ",\"error\":{\"code\":-32000,\"message\":");
                bs_jstr_n(&resp, tb.data && tb.len ? tb.data : "tool error",
                          tb.data && tb.len ? tb.len : 10);
                buf_push_c(&resp, '}');
            }
            buf_puts(&resp, "}\n");
            int twrc = bs_write_all_fd(r->in_fd, resp.data, resp.len);
            buf_free(&ab); buf_free(&tb); buf_free(&resp); arena_free(&a);
            if (twrc != 0) { ptc_fail_kill(r); buf_puts(out, "PTC tool reply failed"); return -1; }
            continue;
        }
        if ((uint64_t)json_i64(msg, "id", -1) == rid) {
            Json *err = json_get(msg, "error"), *res = json_get(msg, "result");
            int rc = -1;
            if (err) buf_puts(out, json_str(err, "message", "PTC error"));
            else if (res) {
                bool ok = json_bool(res, "ok", false);
                const char *bg = json_str(res, "bg_errors", ""), *so = json_str(res, "stdout", ""), *se = json_str(res, "stderr", "");
                if (bg[0]) buf_printf(out, "%s\n", bg);
                if (so[0]) buf_printf(out, "%s\n", so);
                if (se[0]) buf_printf(out, "[stderr]\n%s\n", se);
                if (ok) {
                    Json *v = json_get(res, "value");
                    if (v && v->kind != J_NULL) {
                        if (v->kind == J_STR) buf_puts(out, v->u.str.s);
                        else json_write(out, v);
                    }
                } else {
                    buf_puts(out, json_str(res, "error", "run_code failed"));
                }
                if (json_bool(res, "output_truncated", false)) buf_puts(out, "\n[output truncated]");
                if (!out->len) buf_puts(out, ok ? "(run_code completed with no output)" : "run_code failed");
                if (json_bool(res, "reset", false)) { ptc_fail_kill(r); rc = -1; } else rc = ok ? 0 : -1;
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

int ptc_run_c(void *runner, const char *code, int timeout_ms, volatile sig_atomic_t *cancel_flag, Buf *out) { return ptc_run_ex(runner, code, timeout_ms, 0, cancel_flag, out); }
int ptc_run_for_ctx(ToolContext *ctx, const char *code, int timeout_ms, ptc_tool_dispatch_fn cb, void *cb_ctx, Buf *out) {
    bool eff_net = ctx->allow_net && ctx->sandbox != SANDBOX_READ_ONLY;
    if (ctx->ptc_runner) {
        PtcRunner *cur = (PtcRunner *)ctx->ptc_runner;
        if (!cur->cwd[0] || strcmp(cur->cwd, ctx->cwd) != 0 || cur->sandbox != ctx->sandbox || cur->allow_net != eff_net) {
            if (cur->has_state) ctx->ptc_state_lost = true;
            ptc_stop(ctx->ptc_runner); ctx->ptc_runner = NULL;
        }
    }
    if (!ctx->ptc_runner) {
        ctx->ptc_runner = ptc_start(ctx->cwd, cb, cb_ctx);
        if (ctx->ptc_runner) { ((PtcRunner *)ctx->ptc_runner)->sandbox = ctx->sandbox; ((PtcRunner *)ctx->ptc_runner)->allow_net = eff_net; }
    }
    if (!ctx->ptc_runner) { buf_puts(out, "python3 unavailable for run_code"); return -1; }
    int rc = ptc_run_ex(ctx->ptc_runner, code, timeout_ms, 0, ctx->cancel_flag, out);
    if (((PtcRunner *)ctx->ptc_runner)->state_lost) { ctx->ptc_state_lost = true; ((PtcRunner *)ctx->ptc_runner)->state_lost = false; }
    return rc;
}
int tools_run_code(ToolContext *ctx, const Json *args, Buf *out) {
    const char *code = json_str(args, "code", NULL);
    if (!code || !code[0]) { buf_puts(out, "run_code requires code"); return -1; }
    if (tools_check_deny(ctx, "run_code", code, out) != 0) return -1;
    bool del = guard_code_has_delete(code), spn = guard_code_has_spawn(code), net = guard_code_has_net(code), nb = net && !ctx->allow_net;
    if (nb && ctx->sandbox == SANDBOX_READ_ONLY) { buf_puts(out, "strict sandbox blocks network code"); return -1; }
    if (tools_authorize(ctx, "run_code", code, "run_code", del ? "deletes files" : spn ? "spawns processes" : net ? "uses network" : "python",
                        nb, false, del || spn || nb, del || nb, out, NULL) != 0) return -1;
    return ptc_run_for_ctx(ctx, code, clamp_ptc_timeout(json_i64(args, "timeout_ms", PTC_DEF_TIMEOUT_MS)), ptc_builtin_dispatch, ctx, out);
}

static int run_git(const char *cwd, char *const argv[], Buf *out) {
    int pfd[2]; if (pipe(pfd) != 0) return -1;
    (void)fcntl(pfd[0], F_SETFD, FD_CLOEXEC); (void)fcntl(pfd[1], F_SETFD, FD_CLOEXEC);
    pid_t pid = fork();
    if (pid < 0) { close(pfd[0]); close(pfd[1]); return -1; }
    if (pid == 0) {
        dup2(pfd[1], STDOUT_FILENO); dup2(pfd[1], STDERR_FILENO); close(pfd[0]); close(pfd[1]);
        if (cwd && cwd[0] && chdir(cwd) != 0) _exit(127);
        execvp("git", argv); _exit(127);
    }
    close(pfd[1]); buf_clear(out); char tmp[1024]; ssize_t nr;
    while ((nr = read(pfd[0], tmp, sizeof(tmp))) > 0) buf_push(out, tmp, (size_t)nr);
    close(pfd[0]); int st = 0; while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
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
    if (!bs_path_join2(dir, sizeof(dir), base, slug)) return -1;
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
    out_path[0] = '\0'; char root[PATH_MAX] = "";
    if (git_repo_root(root, sizeof(root)) != 0) { fprintf(stderr, "%s: not inside a git repository\n", BS_COMMAND); return -1; }
    return worktree_create_in_root(root, name, ref, out_path, cap, NULL, 0);
}

int worktree_cli(int argc, char **argv) {
    const char *op = (argc > 0) ? argv[0] : "list";
    char root[PATH_MAX] = "";
    Buf out; buf_init(&out);
    if (git_repo_root(root, sizeof(root)) != 0) { fprintf(stderr, "%s: not inside a git repository\n", BS_COMMAND); buf_free(&out); return 1; }
    int rc = 0;
    if (!strcmp(op, "list") || !strcmp(op, "show")) {
        char *av[] = { (char *)"git", (char *)"worktree", (char *)"list", (char *)"--porcelain", NULL };
        if (run_git(root, av, &out) != 0) { fprintf(stderr, "%s\n", out.data ? out.data : "git failed"); rc = 1; }
        else if (out.data) {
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
        if (git_wt_rm(root, target, force, &out) != 0) { fprintf(stderr, "%s\n", out.data ? out.data : "remove failed"); rc = 1; }
        else printf("removed worktree %s\n", target);
    } else if (!strcmp(op, "gc") || !strcmp(op, "prune")) {
        long max_age = 168;
        bool dry = false, force = false;
        for (int i = 1; i < argc; i++) {
            if (!strcmp(argv[i], "--max-age") && i + 1 < argc) { max_age = strtol(argv[++i], NULL, 10); if (max_age < 0) max_age = 0; else if (max_age > 876000) max_age = 876000; }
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
        if (!dry) { char *pav[] = { (char *)"git", (char *)"worktree", (char *)"prune", NULL }; run_git(root, pav, &out); }
        printf("pruned %zu worktree(s)\n", pruned);
    } else { fprintf(stderr, "unknown worktree subcommand %s\n", op); rc = 1; }
    buf_free(&out);
    return rc;
}
