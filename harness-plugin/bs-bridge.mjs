/**
 * bs-bridge: a small harness plugin that BS loads through its patch overlay.
 *
 * It gives BS three things the ACP surface does not offer:
 *  1. drop-failed-turn: hide a failed turn (its prompt, partial replies and tool
 *     results) from the model context, so a fallback model can be sent the prompt
 *     again from clean context. It uses the session surface "replace" operation
 *     (the same one compaction uses), so the change is durable and resume-safe.
 *  2. set-mode: switch permission preset, approval policy and harness plan mode
 *     in place, without restarting the harness process.
 *  3. plan review: answers the harness `exit_plan_mode` tool's review question by
 *     asking BS, which shows the plan and a yes/no box to the user.
 *  4. keys: provider keys arrive over this pipe and live only in this process's
 *     memory; the harness env carries none, so tool subprocesses cannot read them.
 *  5. guards: shell commands are parsed (shell-guard.mjs) and destructive, unreadable,
 *     privileged or network commands ask first; deny rules block tools outright.
 *  6. sandbox: tool subprocesses get no network unless allowed, and cannot see
 *     credential stores, browser profiles, BS keys/logs/sessions or .env files
 *     outside the project, on bubblewrap, Landlock and Seatbelt alike.
 *  7. .env files are never a key source (only the BS key store or real env vars).
 *
 * Transport: JSON lines over the extra file descriptor named by BS_BRIDGE_FD.
 */
import net from 'node:net';
import { appendFileSync, existsSync, readdirSync, realpathSync, renameSync, statSync } from 'node:fs';
import { execFileSync } from 'node:child_process';
import { homedir } from 'node:os';
import { basename, dirname, isAbsolute, join, resolve } from 'node:path';
import { analyzeCommand, isDestructive, needsNetwork, lex } from './shell-guard.mjs';

const fd = Number(process.env.BS_BRIDGE_FD);

/** Surface node types that belong to a turn and can be hidden after it failed. */
const DROPPABLE = new Set(['assistant/message', 'tool/result']);

function isUserPrompt(event) {
  return event.type === 'user/message' && event.data?.role === 'user' && event.data?.source?.kind === 'user';
}

/**
 * Plan which surface ranges to hide for the last turn. Pure, exported for tests.
 * @param events the session log (each with seq, type, data)
 * @param nodes surface node seqs in model-visible order
 * @returns {{turn:number, ranges:{start:number,end:number,seqs:number[]}[]} | {error:string}}
 */
export function planDrop(events, nodes) {
  let turnStart;
  let turnEnd;
  let lastStep = 1;
  for (let i = events.length - 1; i >= 0; i--) {
    const e = events[i];
    if (turnEnd === undefined && e.type === 'turn/end') turnEnd = e;
    if (e.type === 'step/start' && lastStep === 1 && typeof e.data?.step === 'number') lastStep = e.data.step;
    if (e.type === 'turn/start') { turnStart = e; break; }
  }
  if (!turnStart) return { error: 'no turn to drop' };
  if (!turnEnd || turnEnd.seq < turnStart.seq) return { error: 'last turn is still open' };
  if (turnEnd.data?.reason?.kind === 'completed') return { error: 'last turn completed; nothing to drop' };
  const bySeq = new Map(events.map((e) => [e.seq, e]));
  const ranges = [];
  let cur;
  for (const seq of nodes) {
    const e = bySeq.get(seq);
    const drop = e && seq > turnStart.seq && (DROPPABLE.has(e.type) || isUserPrompt(e));
    if (drop) {
      if (cur) { cur.end = seq; cur.seqs.push(seq); } else { cur = { start: seq, end: seq, seqs: [seq] }; ranges.push(cur); }
    } else cur = undefined;
  }
  return { turn: turnStart.data?.turn ?? 1, step: lastStep, ranges };
}

/**
 * Shell commands that need approval. Delegates to shell-guard, which parses wrappers
 * (bash -c, sh -c, eval, env, xargs, sudo, $(...), find -exec, ; && || pipes) recursively.
 * `isDestructive` stays exported for tests and older callers.
 */
export { isDestructive, analyzeCommand, needsNetwork };

/** Tools that ASK mode asks about: 'edit' (writes files) or 'shell' (runs commands); null = no ask. Pure; exported for tests. */
export function modeAskCategory(name, args = {}) {
  const n = String(name);
  if (n === 'str_replace_editor') return args.command && args.command !== 'view' ? 'edit' : null;
  if (/^(write|edit|multi_edit|apply_patch|notebook_edit)$/.test(n)) return 'edit';
  if (/^(bash|shell|run_command|exec|pwsh|terminal_open|terminal_send)$/.test(n)) return 'shell';
  // Web tools reach the network (through OpenRouter), so ASK mode asks for them like shell commands.
  if (/^(web_search|web_fetch)$/.test(n)) return 'web';
  return null;
}

/** A few lines of what an edit would write, for the ASK prompt. Pure; exported for tests. */
export function editPreview(name, args = {}) {
  const clip = (t, n = 6) => { const l = String(t ?? '').replace(/\n+$/, '').split('\n'); return l.slice(0, n).join('\n') + (l.length > n ? `\n… ${l.length - n} more lines` : ''); };
  if (typeof args.content === 'string') return clip(args.content).slice(0, 600);
  if (typeof args.file_text === 'string') return clip(args.file_text).slice(0, 600);
  const oldS = args.old_string ?? args.old_str ?? args.oldText; const newS = args.new_string ?? args.new_str ?? args.newText;
  if (typeof oldS === 'string' || typeof newS === 'string') return `- ${clip(oldS, 3).replaceAll('\n', '\n- ')}\n+ ${clip(newS, 3).replaceAll('\n', '\n+ ')}`.slice(0, 600);
  return undefined;
}

/** Paths (relative to the user's home) that tool subprocesses and file tools never see. */
export const HIDDEN_HOME = [
  '.ssh', '.gnupg', '.aws', '.config/gh', '.netrc', '.git-credentials', '.docker/config.json', '.kube',
  '.config/gcloud', '.azure', '.npmrc', '.pypirc', '.password-store', '.config/op', '.local/share/keyrings',
  // browser profiles (cookies, saved passwords, sessions)
  '.mozilla', '.config/google-chrome', '.config/chromium', '.config/BraveSoftware', '.config/microsoft-edge', '.config/vivaldi', '.config/opera',
  'snap/firefox', 'snap/chromium', '.var/app/org.mozilla.firefox', '.var/app/com.google.Chrome', '.var/app/org.chromium.Chromium', '.var/app/com.brave.Browser',
  'Library/Application Support/Google/Chrome', 'Library/Application Support/Firefox', 'Library/Application Support/BraveSoftware',
  'Library/Application Support/Microsoft Edge', 'Library/Application Support/Chromium', 'Library/Safari', 'Library/Cookies', 'Library/Keychains',
];
const DOTENV = /^\.env(\..+)?$/;

function inside(p, dir) { return p === dir || p.startsWith(dir.endsWith('/') ? dir : dir + '/'); }
function canon(p) { try { return realpathSync(p); } catch { return p; } }

/**
 * Every path the agent's tools must not read: credential stores, browser profiles, BS's keys,
 * config, logs, session logs and V8 code cache (tools must not plant code the harness runs), and `.env` files in the home folder or in any folder above the
 * project. The project's own .env files stay visible (the project is the user's workspace).
 * Pure apart from listing directories for .env files; exported for tests.
 */
export function hiddenPaths({ home, bsHome, cwd } = {}) {
  const out = [];
  if (home) for (const r of HIDDEN_HOME) out.push(join(home, r));
  if (bsHome) {
    for (const r of ['keys.json', 'config.json', 'logs', 'session-titles.json', join('cache', 'v8'), 'kv-cache']) out.push(join(bsHome, r));
    for (const r of ['.credentials.yaml', 'credentials.yaml', 'sessions', 'storages', '.env', '.env.disabled-by-bscode']) out.push(join(bsHome, 'harness', r));
  }
  const project = cwd ? canon(resolve(cwd)) : undefined;
  const dirs = new Set();
  if (home) dirs.add(resolve(home));
  if (project) for (let d = dirname(project); ; d = dirname(d)) { dirs.add(d); if (d === dirname(d)) break; }
  for (const d of dirs) {
    if (project && inside(canon(d), project)) continue;
    let names = [];
    try { names = readdirSync(d); } catch { continue; }
    for (const n of names) if (DOTENV.test(n)) out.push(join(d, n));
  }
  return [...new Set(out)];
}
/** Older name kept for callers: BS_HOME secrets only. */
export function protectedPaths(home) {
  return hiddenPaths({ bsHome: home });
}
export function isProtected(target, home, opts = {}) {
  const t = canon(target);
  const list = opts.hidden ?? hiddenPaths({ bsHome: home, home: opts.userHome, cwd: opts.cwd });
  if (list.some((p) => { const c = canon(p); return inside(t, c) || inside(target, p); })) return true;
  // a .env file in the home folder or above the project, even one created after startup
  if (DOTENV.test(basename(t)) && opts.cwd) {
    const project = canon(resolve(opts.cwd));
    const d = dirname(t);
    const above = inside(project, d) && !inside(d, project);
    if (above || (opts.userHome && d === canon(opts.userHome) && !inside(d, project))) return true;
  }
  return false;
}

/**
 * Landlock grants are an allow-list, so a hidden path is removed by replacing a grant that
 * contains it with its children (recursively along the path), minus the hidden entries.
 * Pure given `ls`; exported for tests.
 * @param roots granted roots, e.g. ['/']
 * @param hidden absolute paths to leave out
 * @param ls (dir) => names, defaults to readdirSync
 * @param ok (path) => whether the path can be granted (exists, resolves), defaults to existsSync
 */
export function expandGrants(roots, hidden, ls = (d) => readdirSync(d), ok = (p) => existsSync(p)) {
  const hide = new Set(hidden.map((h) => resolve(h)));
  const ancestors = new Set();
  for (const h of hide) for (let p = dirname(h); ; p = dirname(p)) { ancestors.add(p); if (p === dirname(p)) break; }
  const out = [];
  const walk = (dir) => {
    let names;
    try { names = ls(dir); } catch { out.push(dir); return; }
    for (const n of names) {
      const full = join(dir, n);
      if (hide.has(full)) continue;
      if (ancestors.has(full)) walk(full);
      else if (ok(full)) out.push(full);
    }
  };
  for (const r0 of roots) {
    const r = resolve(r0);
    if ([...hide].some((h) => inside(r, h))) continue;
    if (ancestors.has(r)) walk(r); else out.push(r);
  }
  return [...new Set(out)];
}

/**
 * Rewrite one confined argv (runner program, profile args, '--', command) so the command cannot
 * reach the network and cannot see hidden paths. Pure apart from `expandGrants`; exported for tests.
 * @returns the new argv, or throws when network isolation is required but impossible.
 */
export function confineArgv(argv, { hidden = [], allowNet = false, netPrefix = ['unshare', '--map-current-user', '--net', '--'], ls, ok } = {}) {
  const sep = argv.indexOf('--');
  const prog = basename(String(argv[0] ?? ''));
  if (prog === 'bwrap' || (sep > 0 && argv.slice(0, sep).includes('--ro-bind'))) {
    const extra = [];
    for (const p of hidden) {
      let st;
      try { st = statSync(p); } catch { continue; }
      if (st.isDirectory()) extra.push('--tmpfs', canon(p)); else extra.push('--ro-bind', '/dev/null', canon(p));
    }
    if (!allowNet) extra.unshift('--unshare-net');
    return [...argv.slice(0, sep), ...extra, ...argv.slice(sep)];
  }
  if (/landlock/.test(prog)) {
    const ro = []; const rw = [];
    for (let i = 1; i < sep; i += 2) (argv[i] === '--rw' ? rw : ro).push(argv[i + 1]);
    const hideNow = hidden.filter((p) => existsSync(p));
    const roX = expandGrants(ro, hideNow, ls, ok);
    const rwX = expandGrants(rw, hideNow, ls, ok);
    const grants = [...roX.flatMap((r) => ['--ro', r]), ...rwX.flatMap((r) => ['--rw', r])];
    const inner = [argv[0], ...grants, ...argv.slice(sep)];
    if (allowNet) return inner;
    if (!netPrefix) throw Object.assign(new Error('BS cannot block the network for shell commands here (user namespaces are unavailable). Allow network explicitly with --tool-network, or install bubblewrap.'), { code: 'SANDBOX_UNAVAILABLE' });
    return [...netPrefix, ...inner];
  }
  if (prog === 'sandbox-exec' && argv[1] === '-p' && typeof argv[2] === 'string') {
    const deny = hidden.map((p) => `(deny file-read* file-write* (${DOTENV.test(basename(p)) || /\.(json|yaml|netrc)$|credentials$/.test(p) ? 'literal' : 'subpath'} ${JSON.stringify(canon(p))}))`);
    if (!allowNet) deny.push('(deny network*)');
    return [argv[0], '-p', `${argv[2]} ${deny.join(' ')}`, ...argv.slice(3)];
  }
  return argv;
}

/** Which namespace launcher works here for the Landlock path (checked once). */
let netPrefixCache;
export function landlockNetPrefix() {
  if (netPrefixCache !== undefined) return netPrefixCache;
  for (const p of [['unshare', '--map-current-user', '--net', '--'], ['unshare', '-r', '-n', '--']]) {
    try { execFileSync(p[0], [...p.slice(1), 'true'], { stdio: 'ignore', timeout: 3000 }); netPrefixCache = p; return p; } catch { /* next */ }
  }
  netPrefixCache = null;
  return null;
}

/**
 * Tool rules like `Bash(git status)`, `Bash(npm run:*)`, `Bash(rm *)`, `Write`, `Read(./secrets/**)`.
 * Returns the first matching rule or undefined. Pure; exported for tests.
 */
const TOOL_ALIASES = {
  bash: ['bash', 'shell', 'run_command', 'exec'],
  read: ['read', 'read_file', 'view', 'cat'],
  write: ['write', 'write_file', 'create', 'create_file'],
  edit: ['edit', 'apply_patch', 'str_replace', 'multi_edit', 'edit_file', 'multiedit', 'patch'],
  webfetch: ['web_fetch', 'fetch', 'webfetch'],
  websearch: ['web_search', 'websearch'],
  grep: ['grep', 'search'], glob: ['glob', 'find_files', 'ls', 'list'],
};
function globRe(g) {
  return new RegExp('^' + g.split('**').map((part) => part.split('*').map((x) => x.replace(/[.+?^${}()|[\]\\]/g, '\\$&')).join('[^/]*')).join('.*') + '$');
}
/** Every simple command in a script, including ones inside $(...), backticks and subshells. */
function allCommands(cmd, depth = 0) {
  const lx = lex(cmd);
  const out = { cmds: lx.commands.map((c) => c.words.join(' ')), unknown: lx.unknown.length > 0 };
  if (depth < 8) for (const inner of lx.inner) { const r = allCommands(inner, depth + 1); out.cmds.push(...r.cmds); out.unknown ||= r.unknown; }
  return out;
}
function shellSpecMatches(spec, c) {
  const prefix = spec.endsWith(':*') ? spec.slice(0, -2) : undefined;
  return prefix !== undefined ? (c === prefix || c.startsWith(prefix + ' ')) : spec.includes('*') ? globRe(spec).test(c) : c === spec;
}
/**
 * Deny rules (default) match when the whole command or ANY command inside it matches.
 * Allow rules (`{ mode: 'allow' }`) match a shell command only when EVERY command inside it
 * (including $(...) and subshells) matches some allow rule, so `git status; rm -rf ~` is not
 * allowed by `Bash(git status)`. Returns the (first) matching rule or undefined.
 */
export function matchRule(rules, tool, args = {}, cwd = '/', opts = {}) {
  const t = String(tool).toLowerCase();
  const allow = opts.mode === 'allow';
  const shellSpecs = [];
  let shellAny;
  for (const rule of rules ?? []) {
    const m = /^\s*([A-Za-z_][\w-]*)\s*(?:\((.*)\))?\s*$/s.exec(rule);
    if (!m) continue;
    const name = m[1].toLowerCase();
    const names = TOOL_ALIASES[name] ?? [name];
    if (!names.includes(t)) continue;
    const spec = m[2]?.trim();
    if (!spec || spec === '*') return rule;
    if (names === TOOL_ALIASES.bash) {
      const cmd = String(args.command ?? args.cmd ?? '').trim();
      if (!allow) {
        const { cmds } = allCommands(cmd);
        if ([cmd, ...cmds].some((c) => shellSpecMatches(spec, c))) return rule;
      } else { shellSpecs.push([spec, rule]); shellAny ??= rule; }
      continue;
    }
    const p = args.path ?? args.file_path ?? args.filePath ?? args.file ?? args.url ?? args.query;
    if (typeof p !== 'string') continue;
    const abs = /^[a-z]+:\/\//i.test(p) ? p : resolve(cwd, p);
    const pat = /^[a-z]+:\/\//i.test(spec) || spec.startsWith('/') ? spec : resolve(cwd, spec.replace(/^\.\//, ''));
    if (globRe(pat).test(abs) || abs === pat || abs.startsWith(pat.replace(/\/\*\*$/, '') + '/')) return rule;
  }
  if (allow && shellSpecs.length) {
    const cmd = String(args.command ?? args.cmd ?? '').trim();
    const { cmds, unknown } = allCommands(cmd);
    if (unknown || !cmds.length) return undefined;
    let first;
    for (const c of cmds) {
      const hit = shellSpecs.find(([spec]) => shellSpecMatches(spec, c));
      if (!hit) return undefined;
      first ??= hit[1];
    }
    return first ?? shellAny;
  }
  return undefined;
}

export const name = 'bs-bridge';
// rc.5: services must be declared here before ctx.credentials is available. The credentials
// service is needed to hand BS's provider keys to the stock llm-pi-ai resolver over the bridge.
export const inject = ['sessions', 'agents', 'approval', 'planMode', 'permissionPresets', 'userQuestions', 'sandbox', 'fs', 'credentials'];

export function apply(ctx, config = {}) {
  if (!Number.isInteger(fd) || fd < 3) return;
  const home = config?.home ?? config?.bsHome ?? process.env.BS_BRIDGE_HOME;
  const userHome = config?.userHome ?? homedir();
  const cwd = config?.cwd ?? process.env.BS_PROJECT_DIR ?? process.cwd();
  const strict = config?.strict === true;
  let toolNetwork = config?.toolNetwork === true && !strict;
  /** BS's ASK mode: file edits and shell commands ask first (y/a/n), whatever the sandbox would allow. */
  let bsAsk = config?.bsMode === 'ask';
  /** Categories the user approved for the rest of the session ("a" on an ASK prompt): 'edit' | 'shell'. */
  const alwaysOk = new Set();
  const denyRules = Array.isArray(config?.deny) ? config.deny : [];
  const allowRules = Array.isArray(config?.allow) ? config.allow : [];
  const hidden = () => hiddenPaths({ home: userHome, bsHome: home, cwd });
  const status = { keys: 0, credentials: false, guard: false, sandboxMask: false, fsBlock: false, network: toolNetwork ? 'allowed' : 'blocked', notes: [] };
  const sock = new net.Socket({ fd, readable: true, writable: true });
  sock.unref();
  const send = (msg) => { try { sock.write(JSON.stringify(msg) + '\n'); } catch { /* BS went away */ } };
  const waiting = new Map();
  let askForSubagent = async (_exec, _agent, _gm, downstream) => downstream;
  /** Guard findings by tool call id, so each ask shows its own command (asks can overlap). */
  const guardByCall = new Map();
  const callRef = (exec) => {
    const sessionId = exec.agent?.session?.id ?? exec.agent?.id;
    const ref = { callId: exec.callId, sessionId, subagent: !!(exec.agent && ownerRoot(exec.agent)) };
    return ref;
  };
  const sendGuard = (m) => {
    if (m.callId !== undefined) { guardByCall.set(m.callId, m); if (guardByCall.size > 200) guardByCall.delete(guardByCall.keys().next().value); }
    send(m);
  };
  /** The top-level agent that owns `agent` (directly or through nested subagents); undefined for a top-level agent. */
  const ownerRoot = (agent) => {
    try {
      const sub = ctx.get?.('subagents');
      if (sub && typeof sub.rootOf === 'function') {
        const root = sub.rootOf(agent);
        return root && (root.id ?? root.session?.id) !== (agent.id ?? agent.session?.id) ? root : undefined;
      }
    } catch { /* fall through to legacy roots lookup */ }
    let roots; try { roots = ctx.agents.roots?.(); } catch { return undefined; }
    if (!Array.isArray(roots)) return undefined;
    if (roots.includes(agent) || roots.some((r) => (r.id ?? r.session?.id) === (agent.id ?? agent.session?.id))) return undefined;
    const id = agent.id ?? agent.session?.id;
    let list; try { list = ctx.agents.list(); } catch { list = []; }
    const seen = new Set();
    let cur = id;
    for (let i = 0; i < 8 && cur && !seen.has(cur); i++) {
      seen.add(cur);
      const r = roots.find((x) => { try { return ctx.agents.isOwnedBy(cur, x); } catch { return false; } });
      if (r) return r;
      const p = list.find((x) => { try { return ctx.agents.isOwnedBy(cur, x); } catch { return false; } });
      cur = p ? (p.id ?? p.session?.id) : undefined;
    }
    return roots[0];
  };
  /** Commands the user approved for network access: command -> expiry (ms). One use each. */
  const pendingNet = new Map();

  const agentFor = (sessionId) => {
    const agent = ctx.agents.get(sessionId) ?? (ctx.agents.list?.() ?? []).find((a) => a.session?.id === sessionId);
    if (!agent) throw new Error(`no live agent for session ${sessionId}`);
    return agent;
  };

  const setMode = (agent, preset, plan) => {
    ctx.permissionPresets.apply(agent.session, preset, (policy) => ctx.approval.setPolicy(agent, policy));
    const planResult = plan === undefined ? 'unchanged' : ctx.planMode.set(agent, plan);
    return { preset: ctx.permissionPresets.current(agent.session), plan: planResult };
  };

  const ops = {
    'drop-failed-turn': ({ sessionId }) => {
      const agent = agentFor(sessionId);
      const session = agent.session;
      const plan = planDrop(session.snapshotEvents(), [...session.surface.nodes]);
      if ('error' in plan) return { dropped: [], note: plan.error };
      // A system/message must belong to an open step, so the replacement is written when the
      // retried turn opens its first step: before its prompt is appended or any request is built.
      pendingDrops.set(session, plan);
      return { dropped: plan.ranges.flatMap((r) => r.seqs), turn: plan.turn, deferred: true };
    },
    'set-mode': ({ sessionId, preset, plan, bsMode }) => {
      if (typeof bsMode === 'string') bsAsk = bsMode === 'ask';
      return { ...setMode(agentFor(sessionId), preset, plan), ask: bsAsk };
    },
    /** The user answered "a" (always, this session) to an ASK prompt for file edits or shell commands. */
    'always': ({ category }) => { if (category === 'edit' || category === 'shell' || category === 'web') alwaysOk.add(category); return { always: [...alwaysOk] }; },
    'keys': ({ keys }) => {
      // Credentials resolve from this in-memory map first; nothing is written to disk or env.
      for (const [ref, value] of Object.entries(keys ?? {})) if (typeof value === 'string' && value) memKeys.set(ref, value);
      status.keys = memKeys.size;
      try { patchCredentials(); } catch (err) { status.notes.push(`credentials: ${err?.message ?? err}`); }
      return { stored: memKeys.size, credentials: status.credentials };
    },
    'status': () => ({ ...status, hidden: hidden().length, pendingNet: pendingNet.size }),
    'answer': ({ qid, approve, preset }) => {
      const w = waiting.get(qid);
      if (!w) return { ignored: true };
      waiting.delete(qid);
      w(approve, preset);
      return { ok: true };
    },
    /** BS reports the user's answer to a network ask; only an approval opens the network, once. */
    'net': ({ command, allow }) => {
      if (allow && typeof command === 'string' && !strict) pendingNet.set(command, Date.now() + 10 * 60_000);
      else pendingNet.delete(command);
      return { pending: pendingNet.size };
    },
    'tool-network': ({ allow }) => { toolNetwork = allow === true && !strict; status.network = toolNetwork ? 'allowed' : 'blocked'; return { network: status.network }; },
    /** Run a harness slash command (e.g. /compact) on a session. */
    'command': async ({ sessionId, line }) => {
      const agent = agentFor(sessionId);
      // ctx.get reads the optional service without declaring it in `inject` (property access would throw).
      let commands; try { commands = ctx.get?.('commands'); } catch { commands = undefined; }
      if (!commands || typeof commands.execute !== 'function') throw new Error('the harness has no command registry');
      const ac = new AbortController();
      const res = await commands.execute(agent, String(line), [], ac.signal);
      if (res === undefined) throw new Error(`the harness has no ${String(line).split(/\s/)[0]} command`);
      const r = res.result ?? res;
      if (r?.kind === 'error') throw new Error(r.text ?? 'command failed');
      return { done: true, kind: r?.kind ?? 'success', text: r?.text ?? null };
    },
  };

  let buf = '';
  sock.on('data', (chunk) => {
    buf += chunk.toString('utf8');
    let nl;
    while ((nl = buf.indexOf('\n')) >= 0) {
      const line = buf.slice(0, nl); buf = buf.slice(nl + 1);
      if (!line.trim()) continue;
      let msg;
      try { msg = JSON.parse(line); } catch { continue; }
      const op = ops[msg.op];
      Promise.resolve()
        .then(() => { if (!op) throw new Error(`unknown op ${msg.op}`); return op(msg); })
        .then((result) => send({ id: msg.id, ok: true, result }), (err) => send({ id: msg.id, ok: false, error: String(err?.message ?? err) }));
    }
  });
  sock.on('error', () => undefined);

  // ---- keys: in memory only; .env files are never a key source ----
  const memKeys = new Map();
  const DOTENV_SOURCES = new Set(['project-env', 'user-env', 'dotenv']);
  const patchCredentials = () => {
    if (status.credentials) return;
    // rc.5: property access to an undeclared service throws ("without inject"). ctx.get is the
    // stock way to read an optional service; use it first and fall back to the property for
    // older harnesses. Never let the property access throw before ctx.get is tried.
    let cred;
    try { cred = ctx.get?.('credentials'); } catch { cred = undefined; }
    if (!cred) { try { cred = ctx.credentials; } catch { cred = undefined; } }
    if (!cred || typeof cred.resolve !== 'function') { status.notes.push(`credentials: ${cred ? 'no resolve' : 'missing'}`); return; }
    const resolveCred = cred.resolve.bind(cred);
    const describe = typeof cred.describe === 'function' ? cred.describe.bind(cred) : undefined;
    cred.resolve = async (ref) => {
      if (memKeys.has(ref)) return { value: memKeys.get(ref), source: 'env' };
      const r = await resolveCred(ref);
      return r && DOTENV_SOURCES.has(r.source) ? undefined : r;
    };
    if (describe) cred.describe = async (ref) => {
      if (memKeys.has(ref)) return { configured: true, source: 'env', writable: false };
      const d = await describe(ref);
      return d && DOTENV_SOURCES.has(d.source) ? { configured: false, writable: true } : d;
    };
    status.credentials = true;
  };

  // ---- B31: models often send `path` (or filepath/file/filename) to the file tools, which only take `file_path`
  // and reject unknown properties. Rename the alias before the guard and the schema check see the call.
  const FILE_PATH_TOOLS = /^(read|write|edit|read_image)$/;
  const FILE_PATH_ALIASES = ['path', 'filepath', 'filePath', 'file', 'filename', 'fileName'];
  const normalizeFileArgs = (exec) => {
    const args = exec.arguments;
    if (!FILE_PATH_TOOLS.test(String(exec.name)) || !args || typeof args !== 'object' || Array.isArray(args) || args.file_path !== undefined) return;
    const alias = FILE_PATH_ALIASES.find((k) => typeof args[k] === 'string' && args[k]);
    if (!alias) return;
    const { [alias]: value, ...rest } = args;
    const fixed = { ...rest, file_path: value };
    try { exec.arguments = fixed; } catch { /* frozen exec: leave the call as is, the tool names the expected field */ }
    if (exec.arguments !== fixed) { try { delete args[alias]; args.file_path = value; } catch { /* frozen */ } }
  };
  // B34: models leave out bash `description` and use other editors' field names (new_str, oldString, …).
  // The schema requires/rejects those, so the call failed before it ran: default the description to the
  // command, and rename known aliases to the tool's own field names (never over a field that is set).
  const ARG_ALIASES = {
    bash: { cmd: 'command' },
    edit: { old_str: 'old_string', oldString: 'old_string', old_text: 'old_string', oldText: 'old_string', search: 'old_string',
      new_str: 'new_string', newString: 'new_string', new_text: 'new_string', newText: 'new_string', replace: 'new_string', replacement: 'new_string',
      replaceAll: 'replace_all' },
    write: { contents: 'content', text: 'content', file_text: 'content', fileText: 'content', data: 'content' },
  };
  const normalizeToolArgs = (exec) => {
    const name = String(exec.name);
    const map = ARG_ALIASES[name];
    let args = exec.arguments;
    if (!args || typeof args !== 'object' || Array.isArray(args)) return;
    let fixed = args, changed = false;
    if (map) for (const [from, to] of Object.entries(map)) {
      if (fixed[from] === undefined || fixed[to] !== undefined) continue;
      const { [from]: value, ...rest } = fixed;
      fixed = { ...rest, [to]: value }; changed = true;
    }
    if (name === 'bash' && typeof fixed.command === 'string' && (typeof fixed.description !== 'string' || !fixed.description.trim())) {
      const one = fixed.command.trim().split('\n')[0];
      fixed = { ...fixed, description: one.length > 120 ? `${one.slice(0, 117)}...` : one || 'run a command' }; changed = true;
    }
    if (!changed) return;
    try { exec.arguments = fixed; } catch { /* frozen exec */ }
    if (exec.arguments !== fixed) { try { for (const k of Object.keys(args)) if (!(k in fixed)) delete args[k]; Object.assign(args, fixed); } catch { /* frozen */ } }
  };

  // ---- shell guard: deny rules, then destructive / unreadable / privileged / network asks ----
  const isShell = (n) => /^(bash|shell|run_command|exec)$/i.test(String(n));
  const presetOf = (agent) => { try { return ctx.permissionPresets?.current?.(agent.session); } catch { return undefined; } };
  ctx.on('tools/pre-execute', async (exec, next) => {
    try {
      normalizeFileArgs(exec);
      normalizeToolArgs(exec);
      const agent = exec.agent;
      const args = exec.arguments ?? {};
      const denied = matchRule(denyRules, exec.name, args, cwd);
      if (denied) {
        send({ op: 'guard', kind: 'deny', rule: denied, tool: String(exec.name) });
        return { kind: 'deny', reason: `blocked by your deny rule "${denied}"` };
      }
      const cmd = args.command ?? args.cmd;
      if (agent && isShell(exec.name) && typeof cmd === 'string') {
        const policy = ctx.approval?.effectivePolicy?.(agent.session);
        const preset = presetOf(agent);
        const allowed = matchRule(allowRules, exec.name, args, cwd, { mode: 'allow' });
        const a = analyzeCommand(cmd);
        const confined = preset !== 'danger-full-access';
        const netAsk = confined && a.network.length > 0 && !toolNetwork && !strict && !allowed;
        const otherAsk = a.ask && !allowed;
        if (allowed && a.network.length && confined && !strict) pendingNet.set(cmd, Date.now() + 10 * 60_000);
        if (policy === 'ask' && (netAsk || otherAsk)) {
          const kind = netAsk ? 'network' : a.destructive.length ? 'destructive' : a.privileged.length ? 'privileged' : 'unknown';
          const why = netAsk ? `needs the network (${a.network.slice(0, 3).join(', ')}); shell commands run offline unless you allow it`
            : kind === 'destructive' ? `destructive command (${a.destructive.slice(0, 3).join(', ')})`
            : kind === 'privileged' ? `runs with elevated privileges (${a.privileged.slice(0, 2).join(', ')})`
            : `BS cannot fully read this command (${a.unknown.slice(0, 2).join(', ')})`;
          const gm = { op: 'guard', kind, ...callRef(exec), command: cmd.slice(0, 2000), network: a.network, destructive: a.destructive, unknown: a.unknown, privileged: a.privileged };
          sendGuard(gm);
          const downstream = await next();
          if (downstream.kind === 'allow' && gm.subagent) return askForSubagent(exec, agent, gm, downstream);
          if (downstream.kind !== 'allow') return downstream;
          const reason = `${why}; needs your approval`;
          return { kind: 'ask', reason, displayReason: { en: reason, zh: reason } };
        }
      }
      // ASK mode: every file edit and shell command asks (y/a/n) unless an allow rule or an earlier "a" covers it.
      const cat = bsAsk && agent ? modeAskCategory(exec.name, args) : null;
      if (cat && !alwaysOk.has(cat) && !matchRule(allowRules, exec.name, args, cwd, { mode: 'allow' })) {
        const target = cat === 'shell' ? String(cmd ?? args.input ?? args.text ?? '')
          : cat === 'web' ? (exec.name === 'web_fetch' ? String(args.url ?? '') : (Array.isArray(args.queries) ? args.queries.map(String).join(' | ') : String(args.query ?? '')))
          : String(args.path ?? args.file_path ?? args.filePath ?? '');
        const preview = cat === 'edit' ? editPreview(exec.name, args) : undefined;
        const gm = { op: 'guard', kind: cat, ...callRef(exec), tool: String(exec.name), ...(cat === 'shell' ? { command: target.slice(0, 2000) } : cat === 'web' ? { path: target.slice(0, 500) } : { path: target.slice(0, 500), preview }) };
        sendGuard(gm);
        const downstream = await next();
        if (downstream.kind === 'allow' && gm.subagent) return askForSubagent(exec, agent, gm, downstream);
        if (downstream.kind !== 'allow') return downstream;
        const reason = cat === 'shell' ? `ASK mode: run \`${target.slice(0, 120)}\`?` : `ASK mode: ${String(exec.name)} ${target.slice(0, 200) || (cat === 'web' ? '' : 'a file')}?`;
        return { kind: 'ask', reason, displayReason: { en: reason, zh: reason } };
      }
    } catch (err) { ctx.logger?.warn?.('bs-bridge: guard error %o', err); }
    return next();
  }, { prepend: true });
  status.guard = true;

  // Editing a file that does not exist: say so (the fs tool reports "file has not been read", which sends the
  // model off to read a file that is not there).
  ctx.on('tools/post-execute', async (exec, result, next) => {
    try {
      const fp = exec.arguments?.file_path;
      if (String(exec.name) === 'edit' && result?.isError && typeof fp === 'string' && /has not been read|file changed since it was read/.test(JSON.stringify(result.content ?? result.error ?? ''))) {
        const abs = isAbsolute(fp) ? fp : resolve(cwd, fp);
        if (!existsSync(abs)) {
          const text = `cannot edit "${fp}": the file does not exist. Create it with the write tool instead.`;
          return { kind: 'block', feedback: [{ type: 'text', text }] };
        }
      }
    } catch (err) { ctx.logger?.warn?.('bs-bridge: post-execute error %o', err); }
    return next();
  });

  // ---- the sandbox: no network unless allowed, hidden paths on every runner ----
  const allowNetFor = (argv) => {
    if (strict) return false;
    if (toolNetwork) return true;
    const now = Date.now();
    for (const [c, exp] of pendingNet) {
      if (exp < now) { pendingNet.delete(c); continue; }
      if (argv.some((a) => typeof a === 'string' && a.includes(c))) { pendingNet.delete(c); return true; }
    }
    return false;
  };
  const maskSandbox = () => {
    const sb = ctx.sandbox ?? ctx.get('sandbox');
    if (!sb) status.notes.push('sandbox: missing');
    if (!sb || typeof sb.confine !== 'function' || sb.__bsMasked) return;
    const forced = process.env.BS_SANDBOX_RUNNER;
    if (forced && sb.internals && typeof sb.internals === 'object') sb.internals.chain = forced.split(',');
    const orig = sb.confine.bind(sb);
    sb.confine = async (argv, policy, signal) => {
      const allowNet = allowNetFor(argv);
      const out = await orig(argv, policy, signal);
      // The provider returns { argv, enforcement, ... } (older builds returned the bare argv).
      const wrapped = Array.isArray(out) ? out : out?.argv;
      if (!Array.isArray(wrapped) || wrapped === argv) return out;
      const confined = confineArgv(wrapped, { hidden: hidden(), allowNet, netPrefix: landlockNetPrefix() });
      if (process.env.BS_DEBUG_SANDBOX) process.stderr.write(`[bridge] confined: ${JSON.stringify(confined.slice(0, confined.indexOf('--') + 1))}\n`);
      return Array.isArray(out) ? confined : { ...out, argv: confined };
    };
    sb.__bsMasked = true;
    status.sandboxMask = true;
  };
  // ---- the file tools refuse the same paths ----
  const blockFs = () => {
    const fs = ctx.fs ?? ctx.get('fs');
    if (!fs) status.notes.push('fs: missing');
    if (!fs || typeof fs.resolve !== 'function' || fs.__bsBlocked) return;
    const orig = fs.resolve.bind(fs);
    fs.resolve = async (path, opts) => {
      const target = await orig(path, opts);
      const key = target?.targetKey ?? target?.path ?? path;
      if (typeof key === 'string' && isProtected(key, home, { userHome, cwd })) {
        throw Object.assign(new Error(`access to "${target?.displayPath ?? path}" is blocked: BS hides credentials, browser profiles, its own keys and logs, and .env files outside the project`), { code: 'FS_SANDBOX_DENIED' });
      }
      return target;
    };
    fs.__bsBlocked = true;
    status.fsBlock = true;
  };
  try { maskSandbox(); } catch (err) { status.notes.push(`sandbox: ${err?.message ?? err}`); }
  try { blockFs(); } catch (err) { status.notes.push(`fs: ${err?.message ?? err}`); }
  try { patchCredentials(); } catch (err) { status.notes.push(`credentials: ${err?.message ?? err}`); }

  const pendingDrops = new WeakMap();
  ctx.on('session/event', (session, event) => {
    if (event?.type !== 'step/start') return;
    const plan = pendingDrops.get(session);
    if (!plan) return;
    pendingDrops.delete(session);
    const { turn, step } = event.data;
    // Appends cannot nest inside session/event; run right after step/start is published, while
    // the loop is still preparing the request (the prompt and history are assembled later).
    queueMicrotask(() => applyDrop(session, plan, turn, step));
  });
  const applyDrop = (session, plan, turn, step) => {
    const live = new Set(session.surface.nodes);
    try {
      // Replace from the end so earlier positions stay valid.
      for (const r of [...plan.ranges].reverse()) {
        if (!r.seqs.every((q) => live.has(q))) continue;
        session.append('system/message', {
          turn, step,
          message: { id: `bs-dropped-${plan.turn}-${r.start}`, role: 'system', source: { kind: 'system-prompt', note: 'bs-dropped-turn' }, content: [] },
        }, { surfaceOp: { op: 'replace', startSeq: r.start, endSeq: r.end }, sourceEventSeqs: r.seqs });
      }
      send({ op: 'dropped', sessionId: session.id, turn: plan.turn, seqs: plan.ranges.flatMap((r) => r.seqs) });
    } catch (err) {
      ctx.logger?.warn?.('bs-bridge: could not drop the failed turn: %o', err);
      send({ op: 'drop-failed', sessionId: session.id, error: String(err?.message ?? err) });
    }
  };

  ctx.on('user-questions/request', (request, next) => {
    const q = request.questions?.find((x) => x.intent?.kind === 'plan-review');
    if (!q || request.questions.length !== 1) return next();
    const agent = request.agent;
    const qid = `q${++qseq}`;
    return new Promise((resolve, reject) => {
      const onAbort = () => { waiting.delete(qid); send({ op: 'question-closed', qid }); reject(cancelled('plan review aborted')); };
      request.signal?.addEventListener('abort', onAbort, { once: true });
      waiting.set(qid, (approve, preset) => {
        request.signal?.removeEventListener('abort', onAbort);
        if (!approve) { reject(cancelled('the user kept plan mode')); return; }
        try { if (agent && preset) setMode(agent, preset, undefined); } catch (err) { ctx.logger?.warn?.('bs-bridge: preset switch failed: %o', err); }
        resolve({ answers: [{ id: q.id, selected: [q.intent.approve] }] });
      });
      send({ op: 'question', qid, sessionId: agent?.session?.id, kind: 'plan-review', header: q.header, question: q.question, plan: q.detail });
    });
  });

  // ---- subagent approvals: the ACP layer only forwards asks from the sessions it opened, so an
  // ask from a subagent would get no approver and the subagent would hang. Route those to BS. ----
  const approvals = new Map();
  let aseq = 0;
  /** Ask BS (the user) about one subagent request; resolves to an ApprovalOutcome. */
  const askBs = (fields, signal) => {
    const aid = `a${++aseq}`;
    return new Promise((resolve) => {
      if (signal?.aborted) return resolve('cancelled');
      const done = (outcome) => { approvals.delete(aid); signal?.removeEventListener('abort', onAbort); resolve(outcome); };
      const onAbort = () => { send({ op: 'approval-closed', aid }); done('cancelled'); };
      signal?.addEventListener('abort', onAbort, { once: true });
      approvals.set(aid, done);
      send({ op: 'approval', aid, ...fields });
    });
  };
  /**
   * A subagent's tool call that needs the user's yes: subagent sessions do not reach the ACP client
   * (their approval policy may even be "never"), so BS asks the user itself, one dialog per request.
   */
  askForSubagent = async (exec, agent, gm, downstream) => {
    const outcome = await askBs({ callId: exec.callId, tool: String(exec.name), sessionId: agent.session?.id ?? agent.id, guard: gm }, exec.signal);
    if (outcome === 'allowed-once') return downstream;
    return { kind: 'deny', reason: outcome === 'cancelled' ? 'the approval request was cancelled' : 'the user declined this tool call' };
  };
  ctx.on('approval/request', async (request, next) => {
    const agent = request.agent;
    const owner = agent ? ownerRoot(agent) : undefined;
    if (!agent || !owner) return next();
    const g = request.callId !== undefined ? guardByCall.get(request.callId) : undefined;
    return askBs({ callId: request.callId, tool: request.toolName, reason: request.displayReason?.en ?? request.reason, sessionId: agent.session?.id ?? agent.id, guard: g }, request.signal);
  }, { prepend: true });
  ops['approval-answer'] = ({ aid, outcome }) => {
    const done = approvals.get(aid);
    if (!done) return { ignored: true };
    done(outcome === 'allowed-once' ? 'allowed-once' : outcome === 'cancelled' ? 'cancelled' : 'rejected');
    return { ok: true };
  };

  ctx.effect(() => () => { for (const w of waiting.values()) w(false); waiting.clear(); for (const d of approvals.values()) d('cancelled'); approvals.clear(); sock.destroy(); }, 'bs-bridge: close');
  if (process.env.BS_PERF_TRACE) { try { appendFileSync(process.env.BS_PERF_TRACE, `${(performance.timeOrigin + performance.now()).toFixed(1)} ${process.pid} child.bridge.hello\n`); } catch { /* tracing only */ } }
  send({ op: 'hello', version: 1 });
}

function cancelled(message) {
  return Object.assign(new Error(message), { name: 'UserQuestionError', code: 'ASK_CANCELLED' });
}
