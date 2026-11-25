// Round 9: subagent approvals queue, safe restarts, session
// hygiene, BYO provider edges, masked keys, model/effort pickers and tool-argument aliases.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r9-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
const cfgm = await import('../dist/config.js');
const harness = await import('../dist/harness.js');
const bridge = await import('../harness-plugin/bs-bridge.mjs');
const src = (f) => readFileSync(new URL(`../${f}`, import.meta.url), 'utf8');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;

// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
/** Start the scriptable mock endpoint; returns { port, url, stop }. */
async function mock(extra = {}) {
  const port = await freePort();
  const log = join(root, `mock-${port}.log`);
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: log, MOCK_MODELS: 'mock-1,mock-vl,mock-text,mock-loop,mock-think,paid-1', ...extra }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  return { port, log, url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
const byo = (url, more = {}) => ({ ...cfgm.DEFAULT_CONFIG, harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'ask', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-vl', 'mock-text', 'mock-loop', 'mock-think', 'paid-1'], keyEnv: 'R9_MOCKKEY', vision: ['mock-vl'], reasoning: ['mock-think'] } }, ...more });
process.env.R9_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r9\n'); return d; };
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };

test('B20: a subagent shell ask gets its own dialog with command and source; overlapping asks queue and are answered one by one', { timeout: 90000 }, async () => {
  const m = await mock();
  const cwd = repo();
  const h = new harness.Harness(byo(m.url), cwd);
  const asks = [];
  h.on('permission', (a) => asks.push(a));
  try {
    await h.start();
    const sub = '@tool bash {"command":"echo FROM_SUB > sub.txt","description":"write sub"}\\n\\n';
    const p = h.prompt(`@tool subagent {"prompt":"${sub.replace(/"/g, '\\"')}","description":"writer"}\n@tool bash {"command":"sleep 1; echo FROM_PARENT > p.txt","description":"write parent"}`);
    assert.ok(await until(() => asks.length >= 2), `two asks, got ${asks.length}`);
    const parent = asks.find((a) => !a.source), child = asks.find((a) => a.source?.startsWith('subagent '));
    assert.ok(parent && child, JSON.stringify(asks.map((a) => [a.source, a.target])));
    assert.notEqual(parent.id, child.id);
    assert.match(parent.detail, /FROM_PARENT/);
    assert.match(child.detail, /FROM_SUB/);
    // Reject the parent's: the subagent's ask is still pending and is answered on its own.
    parent.resolve(parent.options.find((o) => o.kind.startsWith('reject')).optionId);
    await new Promise((r) => setTimeout(r, 500));
    assert.equal(existsSync(join(cwd, 'sub.txt')), false);
    child.resolve(child.options.find((o) => o.kind === 'allow_once').optionId);
    assert.ok(await until(() => existsSync(join(cwd, 'sub.txt'))), 'subagent command ran after its own yes');
    await p;
    assert.equal(existsSync(join(cwd, 'p.txt')), false, 'parent command stayed rejected');
  } finally { await h.stop().catch(() => undefined); m.stop(); }
});

test('B20: the TUI queues permission asks (one dialog per request, source shown)', () => {
  const app = src('src/tui/App.tsx');
  assert.match(app, /permQueue\.current\.push\(ask\)/);
  assert.match(app, /from \{a\.source \?\? 'main agent'\}/);
  assert.match(app, /setModal\(nextPerm\(\)\)/);
  assert.match(src('harness-plugin/bs-bridge.mjs'), /askForSubagent = async/);
});

test('B19: a restart after switching away from a model resumes the session (the old model stays registered); a failed resume never leaves it dead', { timeout: 120000 }, async () => {
  const m = await mock();
  const cfgFor = () => byo(m.url, { model: 'extra-1', providers: { fakebyo: { baseURL: m.url, models: ['mock-1'], keyEnv: 'R9_MOCKKEY' } } });
  // 1. With the fix: extra-1 -> mock-1 in place, then a settings restart resumes the same session.
  const h = new harness.Harness(cfgFor(), repo());
  try {
    await h.start();
    await h.prompt('hello');
    await h.setModel('fakebyo', 'mock-1');
    const sid = h.sessionId;
    h.cfg.subagentEffort = 'low';
    await h.restart();
    assert.equal(h.sessionId, sid, 'same session resumed');
    const r = await h.prompt('again');
    assert.notEqual(r?.stopReason, undefined);
  } finally { await h.stop().catch(() => undefined); }
  // 2. Without registering the session's models (the 0.2.9 behaviour), the resume fails: BS must
  //    recover (new session, reported) instead of leaving "unknown session" on every prompt.
  const h2 = new harness.Harness(cfgFor(), repo());
  h2.noteSessionModel = () => undefined;
  try {
    await h2.start();
    await h2.prompt('hello');
    await h2.setModel('fakebyo', 'mock-1');
    const sid = h2.sessionId;
    // A revert that cannot help either (the model is still missing) -> falls through to a new session.
    let reverted = false;
    const err = await h2.restart(undefined, { revert: () => { reverted = true; } }).then(() => null, (e) => e);
    console.log('B19 unregistered-resume outcome:', err ? err.message : 'resumed');
    if (err) {
      assert.ok(err instanceof harness.RestartRecovered, String(err));
      assert.ok(reverted);
      assert.match(err.message, /new session started|reverted/);
    }
    assert.ok(h2.conn && h2.sessionId);
    if (err?.how === 'new-session') assert.notEqual(h2.sessionId, sid);
    const r = await h2.prompt('after recovery');
    assert.notEqual(r?.stopReason, undefined, 'prompts work after the recovery');
  } finally { await h2.stop().catch(() => undefined); m.stop(); }
});

/** Run the CLI against its own BS home holding `cfg`. */
function cli(args, { cfg, env = {}, cwd, input = '', timeout = 60000 } = {}) {
  const home = mkdtempSync(join(root, 'home-'));
  if (cfg) writeFileSync(join(home, 'config.json'), JSON.stringify(cfg));
  const r = spawnSync(process.execPath, [CLI, ...args], { cwd: cwd ?? repo(), input, timeout, encoding: 'utf8', env: { ...process.env, BS_HOME: home, NO_COLOR: '1', ...env } });
  return { code: r.status, signal: r.signal, out: r.stdout, err: r.stderr, home };
}

test('S2: a saved always-approve (config, env, project) is not consent: headless refuses and points to --yolo; --yolo runs with a red banner', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const saved = cli(['-p', 'hi'], { cfg: byo(m.url, { mode: 'always-approve' }) });
    assert.equal(saved.code, 2, saved.err);
    assert.match(saved.err, /refusing to run: always-approve is saved in .*config\.json \(permission_mode\)/);
    assert.match(saved.err, /--yolo/);
    const env = cli(['-p', 'hi'], { cfg: byo(m.url), env: { BS_PERMISSION_MODE: 'yolo' } });
    assert.equal(env.code, 2); assert.match(env.err, /saved in env BS_PERMISSION_MODE/);
    const d = repo(); mkdirSync(join(d, '.bs')); writeFileSync(join(d, '.bs', 'config.json'), JSON.stringify({ mode: 'always-approve' }));
    // A project file cannot set the mode at all: it is reported, and the run stays in ask.
    const proj = cli(['-p', 'hi'], { cfg: byo(m.url), cwd: d });
    assert.equal(proj.code, 0, proj.err); assert.match(proj.err, /"mode" is not a project setting; ignored/);
    for (const flag of ['--yolo', '--always-approve', '--dangerously-skip-permissions']) {
      const ok = cli([flag, '-p', 'hi'], { cfg: byo(m.url, { mode: 'always-approve' }) });
      assert.equal(ok.code, 0, ok.err);
      assert.ok(ok.err.includes(`ALWAYS-APPROVE (${flag}): commands run UNSANDBOXED`), ok.err); // B37: names the flag used
      assert.match(ok.out, /PONG/);
    }
    // --permission-mode always-approve on the command line is consent too.
    assert.equal(cli(['--permission-mode', 'always-approve', '-p', 'hi'], { cfg: byo(m.url) }).code, 0);
  } finally { m.stop(); }
});

test('S2: a saved always-approve is restored in the terminal and still refused headless', () => {
  const app = src('src/tui/App.tsx');
  assert.doesNotMatch(app, /No, start in ASK/);
  const c = src('src/cli.ts');
  assert.match(c, /cfg\.mode = 'ask'; \}/);
  assert.match(c, /if \(alwaysApproveSaved\(cfg\)\) cfg\.mode = 'always-approve'/);
});

test('B28: config set subagent_model refuses an id outside a known BYO list, warns when the list is unknown; a bad project file is reported', () => {
  const m = 'http://127.0.0.1:9/v1';
  const bad = cli(['config', 'set', 'subagent_model', 'fakebyo:nosuch'], { cfg: byo(m) });
  assert.equal(bad.code, 2); assert.match(bad.err, /fakebyo has no model nosuch \(its models: mock-1/);
  assert.match(cli(['config', 'get', 'subagent_model'], { cfg: byo(m) }).out, /fakebyo:mock-1/);
  const nolist = byo(m); nolist.providers.fakebyo.models = [];
  const warn = cli(['config', 'set', 'subagent_model', 'fakebyo:nosuch'], { cfg: nolist });
  assert.equal(warn.code, 0, warn.err); assert.match(warn.err, /warning: subagent model fakebyo:nosuch: fakebyo has no model list, so nosuch cannot be checked/);
  // Project files: unknown keys, wrong shapes, non-objects and broken JSON are all reported.
  const d = repo(); mkdirSync(join(d, '.bs'));
  const pf = join(d, '.bs', 'config.json');
  writeFileSync(pf, JSON.stringify({ subagent_model: 'fakebyo:mock-1', fallbackModels: 'x', colour: 'red', visionModel: 'fakebyo:mock-vl' }));
  const w = cfgm.projectWarningsOf(cfgm.effectiveConfig(d)).join('\n');
  assert.match(w, /"subagent_model" has the wrong shape .*config set --project subagent_model/);
  assert.match(w, /"fallbackModels" has the wrong shape/);
  assert.match(w, /"colour" is not a project setting; ignored \(project settings: fallback_models/);
  assert.equal(cfgm.effectiveConfig(d).visionModel, 'fakebyo:mock-vl', 'good fields still apply');
  writeFileSync(pf, '[1,2]');
  assert.match(cfgm.projectWarningsOf(cfgm.effectiveConfig(d)).join('\n'), /is not a JSON object; ignored/);
  writeFileSync(pf, '{"visionModel": ');
  assert.match(cfgm.projectWarningsOf(cfgm.effectiveConfig(d)).join('\n'), /is not valid JSON/);
  // ...and shown by `config show` and at the start of a run.
  writeFileSync(pf, JSON.stringify({ mode: 'always-approve' }));
  assert.match(cli(['config', 'show'], { cfg: byo(m), cwd: d }).out, /"mode" is not a project setting/);
});

test('B30: an exact command (/mode) wins over a longer completion (/model); every handled command is reachable', async () => {
  const app = await import('../dist/tui/App.js');
  assert.ok(app.isExactCommand('/mode'));
  assert.ok(app.isExactCommand('/m'), 'aliases are exact too');
  assert.ok(!app.isExactCommand('/mod'));
  const s = src('src/tui/App.tsx');
  assert.match(s, /if \(c && !isExactCommand\(input\.trim\(\)\)\) \{/);
  const { commandMatches } = await import('../dist/tui/menu.js');
  const names = (q) => commandMatches(app.COMMANDS, q).map((c) => c.name);
  assert.equal(names('/mode')[0], '/mode', 'the exact match is listed first');
  const mo = names('/mo');
  const lastPrefix = Math.max(...mo.map((n, i) => (n.startsWith('/mo') ? i : -1)));
  const firstFuzzy = mo.findIndex((n) => !n.startsWith('/mo'));
  assert.ok(firstFuzzy < 0 || lastPrefix < firstFuzzy, `prefix matches before letters-in-order matches: ${mo.join(' ')}`);
  const cases = new Set([...s.matchAll(/case '(\/[a-z-]+)'/g)].map((x) => x[1]));
  const known = new Set([...app.COMMANDS.map((c) => c.name), ...Object.keys(app.COMMAND_ALIASES), ...app.HIDDEN_COMMANDS]);
  assert.deepEqual([...cases].filter((c) => !known.has(c)), []);
});

test('B24: a BYO provider whose key env is unset names that variable (preflight and harness error)', async () => {
  const cfg = byo('http://127.0.0.1:9/v1');
  cfg.providers.fakebyo.keyEnv = 'MOCKKEY'; delete cfg.providers.fakebyo.noKey;
  const r = cli(['-p', 'hi'], { cfg, env: { MOCKKEY: '', BS_FAKEBYO_API_KEY: '' } });
  assert.equal(r.code, 2);
  assert.match(r.err, /fakebyo has no API key: env MOCKKEY is not set/);
  assert.match(r.err, /login fakebyo/);
  const { readableError } = await import('../dist/models.js');
  process.env.BS_HOME = r.home;
  try {
    assert.match(readableError('Internal error: turn failed: llm-pi-ai: no credential for provider route "fakebyo"; its profile resolves BS_KEY_FAKEBYO, which is not set'), /env MOCKKEY is not set/);
  } finally { delete process.env.BS_HOME; }
});

test('B27: no output ever shows any part of a key (every CLI surface grepped for key fragments)', async () => {
  assert.equal(cfgm.maskKey('sk-or-v1-abcdef0123456789abcdef'), '••••••••');
  assert.equal(cfgm.maskKey('short'), '••••••••');
  const m = await mock();
  try {
    const OR = 'sk-or-v1-QZ7KWPLMNB4XCV8RTY2UHJ6';
    const BYO = 'ZXQWERTPLKJHGF5634MNBV';
    const cfg = byo(m.url);
    const home = mkdtempSync(join(root, 'home-'));
    writeFileSync(join(home, 'config.json'), JSON.stringify(cfg));
    writeFileSync(join(home, 'keys.json'), JSON.stringify({ openrouter: OR }), { mode: 0o600 });
    const d = repo();
    writeFileSync(join(d, '.env'), `OPENROUTER_API_KEY=${OR}\n`);
    const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', R9_MOCKKEY: BYO, BSCODE_NO_UPDATE_CHECK: '1' };
    const runs = [['login', '--status'], ['keys', 'list'], ['providers', 'list'], ['config', 'show'], ['config', 'show', '--json'], ['inspect'], ['inspect', '--json'],
      ['login', '--import-env'], ['-p', 'say hi', '--output-format', 'json'], ['-p', 'say hi'], ['sessions', 'list'], ['doctor', '--json']];
    const frags = (k) => { const body = k.replace(/^sk-or-v1-/, ''); const out = []; for (let i = 0; i + 4 <= body.length; i++) out.push(body.slice(i, i + 4)); return out; };
    const all = [...frags(OR), ...frags(BYO)];
    let seen = 0;
    for (const a of runs) {
      const r = spawnSync(process.execPath, [CLI, ...a], { cwd: d, env, encoding: 'utf8', timeout: 60000 });
      const text = `${r.stdout}\n${r.stderr}`;
      seen += text.length;
      const hit = all.find((f) => text.includes(f));
      assert.equal(hit, undefined, `bscode ${a.join(' ')} printed key fragment ${hit}`);
    }
    for (const f of [join(home, 'logs')].filter(existsSync)) {
      const { readdirSync } = await import('node:fs');
      for (const n of readdirSync(f)) { const t = readFileSync(join(f, n), 'utf8'); const hit = all.find((x) => t.includes(x)); assert.equal(hit, undefined, `log ${n} holds key fragment ${hit}`); }
    }
    assert.ok(seen > 2000, 'the commands produced output');
    const s = src('src/tui/App.tsx');
    assert.ok(!/k\.value\.slice|value\.slice\(0, ?\d\)/.test(s), 'the TUI never slices a key');
  } finally { m.stop(); }
});

const sessionCount = (home, cwd) => {
  const r = spawnSync(process.execPath, [CLI, 'sessions', 'list', '--json'], { cwd, env: { ...process.env, BS_HOME: home, NO_COLOR: '1' }, encoding: 'utf8' });
  try { return JSON.parse(r.stdout).length; } catch { return /no sessions/.test(r.stdout) ? 0 : -1; }
};

test('B21: a turn stopped by REPEATED_TOOL_CALL or MAX_STEPS after doing work is kept, with how to resume it', async () => {
  const m = await mock();
  try {
    const d = repo();
    const loop = cli(['-p', 'loop', '-m', 'fakebyo:mock-loop', '--permission-mode', 'auto'], { cfg: byo(m.url, { maxRepeatToolCalls: 3 }), cwd: d });
    assert.equal(loop.code, 1);
    assert.match(loop.err, /same bash call|REPEATED|repeat/i);
    // A stopped run that did work (tool calls) is kept and says how to resume it; only an empty run is dropped.
    assert.match(loop.err, /session saved · resume: /);
    assert.equal(sessionCount(loop.home, d), 1);
    const steps = cli(['-p', '@tool bash {"command":"echo a","description":"a"}\n@tool bash {"command":"echo b","description":"b"}\n@tool bash {"command":"echo c","description":"c"}', '--permission-mode', 'auto'], { cfg: byo(m.url, { maxSteps: 1 }), cwd: d });
    assert.match(steps.err, /max_steps/); assert.match(steps.err, /session saved · resume: /); assert.equal(sessionCount(steps.home, d), 1);
    const ok = cli(['-p', 'hi'], { cfg: byo(m.url), cwd: d });
    assert.equal(ok.code, 0);
    assert.equal(sessionCount(ok.home, d), 1, 'a normal turn is still saved');
  } finally { m.stop(); }
});

test('B23 + B21: SIGINT with --output-format json prints exactly one final JSON line; a run that started a tool keeps its session', async () => {
  const m = await mock();
  try {
    const d = repo();
    const home = mkdtempSync(join(root, 'home-'));
    writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
    const c = spawn(process.execPath, [CLI, '-p', '@tool bash {"command":"sleep 30","description":"wait"}', '--permission-mode', 'auto', '--output-format', 'json'], { cwd: d, env: { ...process.env, BS_HOME: home, NO_COLOR: '1' } });
    let out = ''; let err = '';
    c.stdout.on('data', (b) => { out += b; }); c.stderr.on('data', (b) => { err += b; });
    assert.ok(await until(() => /→ bash/.test(err), 30000), err);
    await new Promise((r) => setTimeout(r, 500));
    c.kill('SIGINT');
    const code = await new Promise((r) => c.on('exit', (x) => r(x)));
    assert.equal(code, 130);
    const lines = out.trim().split('\n').filter(Boolean);
    assert.equal(lines.length, 1, out);
    assert.equal(JSON.parse(lines[0]).code, 'INTERRUPTED');
    // The run had started a tool call, so its session is kept (only a run that did nothing is dropped).
    assert.equal(sessionCount(home, d), 1);
  } finally { m.stop(); }
});

test('B22: a hangup on an idle TUI (signal delivered twice, as a closed terminal does) saves no "(untitled) 0 turns"', async () => {
  const m = await mock();
  try {
    const d = repo();
    const home = mkdtempSync(join(root, 'home-'));
    writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
    const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
    const c = ptySpawn(`${process.execPath} ${CLI}`, { cwd: d, env, stdio: ['pipe', 'pipe', 'pipe'] });
    c.stdout.on('data', () => undefined);
    // An idle TUI starts no session until the first prompt (v0.2.4x), so wait for the TUI itself, then hang up.
    let pid;
    assert.ok(await until(() => (pid = cliPid(c.pid)) !== undefined, 30000), 'found the TUI pid');
    await new Promise((r) => setTimeout(r, 1500));
    process.kill(Number(pid), 'SIGHUP');
    await new Promise((r) => setTimeout(r, 50));
    try { process.kill(Number(pid), 'SIGHUP'); } catch { /* already gone */ }
    assert.ok(await until(() => { try { process.kill(Number(pid), 0); return false; } catch { return true; } }, 20000), 'the TUI exited');
    assert.ok(await until(() => sessionCount(home, d) === 0, 15000), 'no "(untitled) 0 turns" session survives');
    try { c.kill('SIGTERM'); } catch { /* done */ }
  } finally { m.stop(); }
});

test('B25: /model provider:model parses the provider and switches it (as /subagents and -m do)', async () => {
  const s = src('src/tui/App.tsx');
  // v0.2.12 (B40): --session is stripped first and passed on.
  const modelCase = s.slice(s.indexOf("case '/model'"), s.indexOf("case '/provider'"));
  assert.match(modelCase, /sessionArg\(arg\)/);
  assert.match(modelCase, /parseTarget\(a, cfg\)/);
  assert.match(modelCase, /switchModel\(t\.provider, t\.model, session\)/);
  const { parseTarget } = await import('../dist/models.js');
  const cfg = { ...byo('http://x/v1'), provider: 'openrouter', model: 'openai/gpt-oss-20b:free' };
  assert.deepEqual(parseTarget('fakebyo:mock-think', cfg), { provider: 'fakebyo', model: 'mock-think' });
  assert.deepEqual(parseTarget('deepseek/deepseek-r1:free', cfg), { provider: 'openrouter', model: 'deepseek/deepseek-r1:free' }, 'an OpenRouter :free id is not a provider');
});

test('B26: the image message suggests setting vision_model only when it is not set', async () => {
  const { imageInputMessage } = harness;
  const base = { ...byo('http://x/v1'), model: 'mock-text' };
  const none = imageInputMessage({ ...base, visionModel: '' }, 'no');
  assert.match(none, /config set vision_model fakebyo:<model>/);
  const good = imageInputMessage({ ...base, visionModel: 'fakebyo:mock-vl' }, 'no');
  assert.doesNotMatch(good, /config set vision_model fakebyo:<model>/);
  assert.match(good, /Your vision_model fakebyo:mock-vl takes images: pick it for this turn below, or switch to it with \/model fakebyo:mock-vl/);
  assert.match(good, /providers vision fakebyo mock-text/, 'still says how to mark the current model');
  // A BYO vision_model counts as marked; an OpenRouter id outside the catalog does not.
  const bad = imageInputMessage({ ...base, provider: 'openrouter', model: 'nosuch/text-only', visionModel: 'openrouter:nosuch/also-text' }, 'unknown');
  assert.match(bad, /Your vision_model openrouter:nosuch\/also-text is not a known image model either: pick one from `bscode models --vision`/);
  assert.doesNotMatch(bad, /<model>`/);
});

test('B29: effort picker offers only what the model takes (nothing for non-reasoning); `models` shows the TUI reasoning label', async () => {
  const s = src('src/tui/App.tsx');
  // The levels come from the model's reasoning info, so the picker works before the backend has started.
  assert.match(s, /const choices = \['', \.\.\.reasoningFor\(cfg\.provider, cfg\.model, cfg\)\.levels\];\n\s*if \(choices\.length < 2\) \{/);
  assert.match(s, /takes no reasoning effort/);
  assert.doesNotMatch(s, /effortChoices\(\) : EFFORTS/, 'no fallback to every level');
  const r = cli(['models'], { cfg: byo('http://127.0.0.1:9/v1') });
  assert.equal(r.code, 0, r.err);
  const line = (id) => r.out.split('\n').find((l) => new RegExp(`\\s${id}\\s`).test(l)) ?? '';
  assert.match(line('mock-think'), /effort minimal\|low\|medium\|high/);
  assert.doesNotMatch(line('mock-1'), /reasoning|effort/);
  const { reasoningLabel } = await import('../dist/models.js');
  assert.equal(reasoningLabel('fakebyo', 'mock-think', byo('x')), 'effort minimal|low|medium|high', 'the same label the TUI picker uses');
});

test('B31: the file tools accept path / filepath / file as aliases for file_path', { timeout: 60000 }, async () => {
  const m = await mock();
  try {
    const d = repo();
    writeFileSync(join(d, 'a.txt'), 'hello alias\n');
    for (const k of ['path', 'filepath', 'file']) {
      const r = cli(['-p', `@tool read {"${k}":"${join(d, 'a.txt')}"}`, '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
      assert.equal(r.code, 0, r.err);
      // The summary line is cut at a fixed width, so a long temp path can cut off `<type>file</type>`: check the path only.
      assert.match(r.out + r.err, /<path>/, `${k} works: ${r.out} ${r.err}`);
      assert.doesNotMatch(r.out + r.err, /Error|is a directory|EISDIR/, `${k}: no error`);
      assert.doesNotMatch(r.out + r.err, /missing required property/);
    }
    const w = cli(['-p', `@tool write {"path":"${join(d, 'w.txt')}","content":"via alias\\n"}`, '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.equal(w.code, 0, w.err);
    assert.equal(readFileSync(join(d, 'w.txt'), 'utf8'), 'via alias\n');
    const bad = cli(['-p', '@tool read {"nofile":"x"}', '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.match(bad.out + bad.err, /missing required property "file_path"/, 'without any alias the error still names the expected field');
  } finally { m.stop(); }
});

test('B32: separate agent messages stay apart in the guard JSON text and in the TUI', async () => {
  const m = await mock();
  try {
    const d = repo();
    const r = cli(['-p', 'loop', '-m', 'fakebyo:mock-loop', '--permission-mode', 'auto', '--output-format', 'json'], { cfg: byo(m.url, { maxRepeatToolCalls: 3 }), cwd: d });
    const j = JSON.parse(r.out.trim().split('\n').filter((l) => l.startsWith('{')).pop());
    assert.equal(j.code, 'REPEATED_TOOL_CALL');
    assert.match(j.text, /^Checking again\.\n\nChecking again\./);
    assert.doesNotMatch(j.text, /\.Checking/);
  } finally { m.stop(); }
  const s = src('src/cli.ts');
  assert.match(s, /if \(mid && lastMid && mid !== lastMid\) stepBreak = true;/, 'headless: a new messageId is a new step');
  assert.match(s, /agent_thought_chunk'\) \{ if \(answer\) stepBreak = true; \}/);
  const { appendTextChunk } = await import('../dist/tui/lines.js');
  let es = [];
  es = appendTextChunk(es, 'assistant', 'Step one. ', 'm1');
  es = appendTextChunk(es, 'assistant', 'still one.', 'm1');
  es = appendTextChunk(es, 'assistant', 'Step two.', 'm2');
  assert.deepEqual(es.map((e) => e.text), ['Step one. still one.', 'Step two.']);
  assert.equal(es[0].open, false);
  es = appendTextChunk(es, 'assistant', ' more', undefined);
  assert.equal(es[1].text, 'Step two. more', 'chunks without a messageId keep joining the open entry');
});

test('Enter inside a paste: a pasted chunk never confirms a permission dialog; an input dialog submits only up to its Enter', { timeout: 90000 }, async () => {
  const app = await import('../dist/tui/App.js');
  assert.deepEqual(app.inputDialogChunk('', 'sk-test\r'), { submit: 'sk-test' });
  assert.deepEqual(app.inputDialogChunk('ab', 'cd\rrest typed after'), { submit: 'abcd' }, 'text after the Enter is dropped');
  assert.deepEqual(app.inputDialogChunk('ab', 'cd'), { value: 'abcd' });
  assert.equal(app.isDialogKeyChunk('y', {}), true);
  assert.equal(app.isDialogKeyChunk('', { return: true }), true);
  for (const paste of ['y\r', 'a\ry\r', 'hello\rworld\r', 'n\r']) assert.equal(app.isDialogKeyChunk(paste, {}), false, JSON.stringify(paste));
  // End to end in a real pty: a permission dialog is open; a paste of "a\ry\r" (hotkeys and Enters) does nothing; a single "y" allows.
  const m = await mock();
  try {
    const d = repo();
    const home = mkdtempSync(join(root, 'home-'));
    writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
    const marker = join(d, 'marker.txt');
    const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
    const c = ptySpawn(`${process.execPath} ${CLI} --permission-mode ask`, { cwd: d, env, stdio: ['pipe', 'pipe', 'pipe'] });
    let out = '';
    c.stdout.on('data', (b) => { out += b.toString(); });
    try {
      assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
      await new Promise((r) => setTimeout(r, 800));
      c.stdin.write(`@tool bash {"command":"touch ${marker}","description":"mark"}`);
      await new Promise((r) => setTimeout(r, 300));
      c.stdin.write('\r');
      assert.ok(await until(() => /Esc reject/.test(out), 30000), 'permission dialog open');
      await new Promise((r) => setTimeout(r, 1000)); // past DIALOG_ARM_MS
      c.stdin.write('a\ry\r');
      await new Promise((r) => setTimeout(r, 2500));
      assert.equal(existsSync(marker), false, 'the paste did not approve the command');
      // v0.2.12 (B39): the paste went to the input box, so a later y is text too; clear it, pick with ↑/↓, then y answers.
      c.stdin.write('y');
      await new Promise((r) => setTimeout(r, 800));
      assert.equal(existsSync(marker), false, 'a y after the paste is input text, not an answer');
      c.stdin.write('\x15'); await new Promise((r) => setTimeout(r, 300));
      c.stdin.write('\x1b[B'); await new Promise((r) => setTimeout(r, 200)); c.stdin.write('\x1b[A'); await new Promise((r) => setTimeout(r, 300));
      c.stdin.write('y');
      assert.ok(await until(() => existsSync(marker), 20000), 'y after an explicit ↑/↓ with an empty input approves it (the dialog was live)');
    } finally {
      const pid = spawnSync('pgrep', ['-P', String(c.pid), '-f', 'dist/cli.js'], { encoding: 'utf8' }).stdout.trim().split('\n')[0];
      if (pid) try { process.kill(Number(pid), 'SIGTERM'); } catch { /* gone */ }
      try { c.kill('SIGTERM'); } catch { /* done */ }
    }
  } finally { m.stop(); }
});

test('Minor: a plan-mode write the read-only sandbox blocks exits 3; editing a missing file says it does not exist', { timeout: 60000 }, async () => {
  const m = await mock();
  try {
    const d = repo();
    const p = cli(['-p', `@tool write {"file_path":"${join(d, 'p.txt')}","content":"x\\n"}`, '--permission-mode', 'plan', '--output-format', 'json'], { cfg: byo(m.url), cwd: d });
    assert.equal(p.code, 3, p.err);
    assert.equal(existsSync(join(d, 'p.txt')), false);
    const j = JSON.parse(p.out.trim().split('\n').filter((l) => l.startsWith('{')).pop());
    assert.deepEqual(j.declined, [`read-only sandbox blocked write ${join(d, 'p.txt')}`]);
    assert.match(p.err, /declined by plan mode \(read-only sandbox\)/);
    const ok = cli(['-p', `@tool read {"file_path":"${join(d, 'README.md')}"}`, '--permission-mode', 'plan'], { cfg: byo(m.url), cwd: d });
    assert.equal(ok.code, 0, 'reads in plan mode still exit 0');
    const e = cli(['-p', `@tool edit {"file_path":"${join(d, 'nope.txt')}","old_string":"a","new_string":"b"}`, '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.match(e.err, /the file does not exist/);
    assert.doesNotMatch(e.err, /has not been read/);
    writeFileSync(join(d, 'there.txt'), 'a\n');
    const e2 = cli(['-p', `@tool edit {"file_path":"${join(d, 'there.txt')}","old_string":"a","new_string":"b"}`, '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.equal(e2.code, 0, e2.err);
    assert.equal(readFileSync(join(d, 'there.txt'), 'utf8'), 'b\n', 'an existing file edits cleanly');
  } finally { m.stop(); }
});
