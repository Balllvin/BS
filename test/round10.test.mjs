// Round 10: provider:model everywhere, tool-argument leniency,
// shell writes in plan mode, concurrent hangups, the always-approve banner and BYO routing.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r10-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
delete process.env.BS_MODEL;
delete process.env.BS_PROVIDER;
const cfgm = await import('../dist/config.js');
const src = (f) => readFileSync(new URL(`../${f}`, import.meta.url), 'utf8');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;

// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
async function mock(extra = {}) {
  const port = await freePort();
  const log = join(root, `mock-${port}.log`);
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: log, MOCK_MODELS: 'mock-1,mock-vl,mock-text', ...extra }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  const models = () => (existsSync(log) ? readFileSync(log, 'utf8').trim().split('\n').filter(Boolean).map((l) => JSON.parse(l).model) : []);
  return { port, log, models, url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
const byo = (url, more = {}) => ({ ...cfgm.DEFAULT_CONFIG, harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'ask',
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-vl', 'mock-text'], keyEnv: 'R10_MOCKKEY', vision: ['mock-vl'] } }, ...more });
process.env.R10_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r10\n'); return d; };
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };
function cli(args, { cfg, env = {}, cwd, home, input = '', timeout = 60000 } = {}) {
  home ??= mkdtempSync(join(root, 'home-'));
  if (cfg) writeFileSync(join(home, 'config.json'), JSON.stringify(cfg));
  const r = spawnSync(process.execPath, [CLI, ...args], { cwd: cwd ?? repo(), input, timeout, encoding: 'utf8', env: { ...process.env, BS_HOME: home, NO_COLOR: '1', ...env } });
  return { code: r.status, signal: r.signal, out: r.stdout, err: r.stderr, home };
}
const sessionCount = (home, cwd) => {
  const r = spawnSync(process.execPath, [CLI, 'sessions', 'list', '--json'], { cwd, env: { ...process.env, BS_HOME: home, NO_COLOR: '1' }, encoding: 'utf8' });
  try { return JSON.parse(r.stdout).length; } catch { return /no sessions/.test(r.stdout) ? 0 : -1; }
};

test('B33: -m provider:model, a saved provider:model and BS_MODEL select the provider; the prefix is never sent as part of the id', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const onOr = byo(m.url, { provider: 'openrouter', model: 'openai/gpt-oss-20b:free' });
    const a = cli(['-p', 'hi', '-m', 'fakebyo:mock-1', '--output-format', 'json'], { cfg: onOr });
    assert.equal(a.code, 0, a.err);
    const ja = JSON.parse(a.out.trim().split('\n').pop());
    assert.equal(ja.model, 'mock-1');
    assert.match(ja.text, /PONG from mock-1/);
    const b = cli(['-p', 'hi', '--output-format', 'json'], { cfg: { ...onOr, model: 'fakebyo:mock-text' } });
    assert.equal(b.code, 0, b.err);
    assert.equal(JSON.parse(b.out.trim().split('\n').pop()).model, 'mock-text', 'a saved provider:model');
    const c = cli(['-p', 'hi', '--output-format', 'json'], { cfg: onOr, env: { BS_MODEL: 'fakebyo:mock-vl' } });
    assert.equal(c.code, 0, c.err);
    assert.equal(JSON.parse(c.out.trim().split('\n').pop()).model, 'mock-vl', 'BS_MODEL provider:model');
    assert.deepEqual([...new Set(m.models())].sort(), ['mock-1', 'mock-text', 'mock-vl'], 'the mock never saw a provider prefix');
    const clash = cli(['-p', 'hi', '-m', 'fakebyo:mock-1', '--provider', 'openrouter'], { cfg: onOr });
    assert.equal(clash.code, 2);
    assert.match(clash.err, /names provider fakebyo but --provider openrouter was given/);
    // config set model provider:model stores the provider and the bare id.
    const set = cli(['config', 'set', 'model', 'fakebyo:mock-text'], { cfg: onOr });
    assert.equal(set.code, 0, set.err);
    const saved = JSON.parse(readFileSync(join(set.home, 'config.json'), 'utf8'));
    assert.equal(saved.provider, 'fakebyo'); assert.equal(saved.model, 'mock-text');
    // OpenRouter ids with a colon variant stay on OpenRouter.
    assert.deepEqual(cfgm.splitModelRef('poolside/laguna-s-2.1:free', onOr), { model: 'poolside/laguna-s-2.1:free' });
  } finally { m.stop(); }
});

test('B34: bash without description runs (defaults to the command); edit/write accept old_str/new_str/oldString/contents aliases', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const d = repo();
    writeFileSync(join(d, 'f.txt'), 'alpha\nbeta\n'); writeFileSync(join(d, 'g.txt'), 'one\ntwo\n');
    const p = ['@tool bash {"command":"echo HI > a.txt"}', '@tool bash {"command":"echo HO > b.txt","description":""}',
      '@tool read {"file_path":"f.txt"}', '@tool edit {"file_path":"f.txt","old_str":"beta","new_str":"gamma"}',
      '@tool read {"file_path":"g.txt"}', '@tool edit {"file_path":"g.txt","oldString":"two","newString":"three"}',
      '@tool write {"file_path":"w.txt","contents":"written\\n"}'].join('\n');
    const r = cli(['-p', p, '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.equal(r.code, 0, r.err);
    assert.equal(readFileSync(join(d, 'a.txt'), 'utf8'), 'HI\n');
    assert.equal(readFileSync(join(d, 'b.txt'), 'utf8'), 'HO\n');
    assert.equal(readFileSync(join(d, 'f.txt'), 'utf8'), 'alpha\ngamma\n');
    assert.equal(readFileSync(join(d, 'g.txt'), 'utf8'), 'one\nthree\n');
    assert.equal(readFileSync(join(d, 'w.txt'), 'utf8'), 'written\n');
    assert.doesNotMatch(r.err, /failed/);
  } finally { m.stop(); }
});

test('B35: a shell write blocked by plan mode / the read-only sandbox is a decline (exit 3, declined set); a read-only command still exits 0', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const d = repo();
    const w = cli(['-p', '@tool bash {"command":"echo X > plan.txt","description":"write plan"}', '--permission-mode', 'plan', '--output-format', 'json'], { cfg: byo(m.url), cwd: d });
    assert.equal(w.code, 3, w.err);
    const j = JSON.parse(w.out.trim().split('\n').pop());
    assert.deepEqual(j.declined, ['read-only sandbox blocked bash echo X > plan.txt']);
    assert.match(w.err, /declined by plan mode \(read-only sandbox\)/);
    assert.equal(existsSync(join(d, 'plan.txt')), false);
    const s = cli(['-p', '@tool bash {"command":"touch s.txt","description":"touch"}', '--sandbox', 'read-only', '--permission-mode', 'auto'], { cfg: byo(m.url), cwd: d });
    assert.equal(s.code, 3, s.err);
    const ok = cli(['-p', '@tool bash {"command":"ls","description":"list"}', '--permission-mode', 'plan', '--output-format', 'json'], { cfg: byo(m.url), cwd: d });
    assert.equal(ok.code, 0, ok.err);
    assert.equal(JSON.parse(ok.out.trim().split('\n').pop()).declined, undefined);
    const allowed = cli(['-p', '@tool bash {"command":"echo X > plan.txt","description":"write plan"}', '--permission-mode', 'plan', '--allow-declines'], { cfg: byo(m.url), cwd: d });
    assert.equal(allowed.code, 0, '--allow-declines keeps exit 0');
  } finally { m.stop(); }
});

test('B36: six idle TUIs hung up at the same moment (tmux kill-server) all drop their empty sessions', { timeout: 180000 }, async () => {
  const m = await mock();
  const kids = [];
  try {
    const d = repo();
    const home = mkdtempSync(join(root, 'home-'));
    writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
    const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
    for (let i = 0; i < 6; i++) {
      const c = ptySpawn(`${process.execPath} ${CLI}`, { cwd: d, env, stdio: ['pipe', 'pipe', 'pipe'] });
      c.stdout.on('data', () => undefined);
      kids.push(c);
    }
    // An idle TUI boots its backend on the first prompt, so there is no session yet. Give the six time to start.
    await new Promise((r) => setTimeout(r, 4000));
    const pids = kids.map((c) => cliPid(c.pid) ?? 0);
    assert.equal(pids.filter(Boolean).length, 6, 'found all six TUI pids');
    for (const p of pids) process.kill(p, 'SIGHUP'); // all at once, as a closing terminal server does
    const dead = (p) => { try { process.kill(p, 0); return false; } catch { return true; } };
    assert.ok(await until(() => pids.every(dead), 60000), 'every TUI exited');
    // pgrep -f matches the `sh -c` wrapper `script` runs, so `pids` exit first; each TUI gets its hangup when
    // `script` closes the terminal and drops its session a moment later. Wait for that, not a fixed race.
    assert.ok(await until(() => sessionCount(home, d) === 0, 15000), 'no "(untitled) 0 turns" session survives');
    const { readdirSync, existsSync } = await import('node:fs');
    const sessions = join(home, 'harness', 'sessions');
    assert.deepEqual(existsSync(sessions) ? readdirSync(sessions).filter((n) => n.startsWith('.deleting-')) : [], [], 'no half-deleted folders');
  } finally { for (const c of kids) { try { c.kill('SIGTERM'); } catch { /* done */ } } m.stop(); }
});

test('B36: session listing and drop tolerate folders vanishing under them', () => {
  const s = src('src/sessions.ts');
  assert.match(s, /try \{ entries = readdirSync\(pdir, \{ withFileTypes: true \}\); \} catch \{ continue; \}/);
  assert.match(s, /const dir = sessionDirById\(id\);/);
  assert.match(s, /renameSync\(s\.dir, trash\)/);
  assert.match(s, /rmdirSync\(proj_of\(s\.dir\)\)/);
});

test('B37: the always-approve banner names the flag actually used', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const cases = [
      [['--yolo'], '--yolo'],
      [['--always-approve'], '--always-approve'],
      [['--dangerously-skip-permissions'], '--dangerously-skip-permissions'],
      [['--permission-mode', 'always-approve'], '--permission-mode always-approve'],
      [['--permission-mode=always-approve'], '--permission-mode always-approve'],
      [['--mode', 'always-approve'], '--mode always-approve'],
      [['--permission-mode', 'plan', '--dangerously-skip-permissions'], '--dangerously-skip-permissions'],
    ];
    for (const [flags, shown] of cases) {
      const r = cli([...flags, '-p', 'hi'], { cfg: byo(m.url) });
      assert.equal(r.code, 0, r.err);
      assert.ok(r.err.includes(`ALWAYS-APPROVE (${shown}): commands run UNSANDBOXED`), `${flags.join(' ')} -> ${r.err}`);
      if (shown !== '--yolo') assert.ok(!r.err.includes('(--yolo)'), r.err);
    }
    const plain = cli(['-p', 'hi'], { cfg: byo(m.url) });
    assert.ok(!plain.err.includes('ALWAYS-APPROVE'), 'no banner without a flag');
    // The TUI has no top banner any more (removed on purpose); its footer mode names the flag used, until the mode changes.
    const app = src('src/tui/App.tsx');
    assert.match(app, /cfg\.mode === 'always-approve' && yoloFlag && cfg\.mode === initialCfg\.mode \? ` \(\$\{yoloFlag\}\)` : ''/);
    assert.match(app, /mode: modeText,/);
    assert.match(src("src/cli.ts"), /yoloFlag: alwaysApproveFlag\(cfg\)/);
    for (const f of ['CHANGELOG.md', 'COMMANDS.md']) {
      const t = src(f);
      for (const flag of ['--yolo', '--always-approve', '--dangerously-skip-permissions', '--permission-mode always-approve']) assert.ok(t.includes(flag), `${f} documents ${flag}`);
    }
  } finally { m.stop(); }
});

test('B38: a bare OpenRouter-looking -m on a saved BYO provider is never routed silently', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const cfg = byo(m.url, { providers: { fakebyo: { baseURL: m.url, models: ['mock-1', 'org/listed-model'], keyEnv: 'R10_MOCKKEY' } } });
    const bad = cli(['-p', 'hi', '-m', 'deepseek/deepseek-v4-flash'], { cfg });
    assert.equal(bad.code, 2, bad.err);
    assert.match(bad.err, /refusing to guess the provider: -m deepseek\/deepseek-v4-flash: the active provider is fakebyo/);
    assert.match(bad.err, /-m openrouter:deepseek\/deepseek-v4-flash/);
    assert.match(bad.err, /--provider fakebyo/);
    assert.deepEqual(m.models(), [], 'nothing reached the BYO server');
    // Explicit choices go through: provider prefix, --provider, a listed id, an id without a slash.
    for (const args of [['-m', 'fakebyo:org/other'], ['--provider', 'fakebyo', '-m', 'org/other'], ['-m', 'org/listed-model'], ['-m', 'mock-1']]) {
      const r = cli(['-p', 'hi', ...args, '--output-format', 'json'], { cfg });
      assert.equal(r.code, 0, `${args.join(' ')}: ${r.err}`);
      assert.ok(!/refusing to guess/.test(r.err));
    }
    assert.deepEqual(m.models(), ['org/other', 'org/other', 'org/listed-model', 'mock-1']);
    // On OpenRouter the check never fires (inspect shows the resolved target without a network call).
    const or = cli(['inspect', '-m', 'deepseek/deepseek-v4-flash', '--provider', 'openrouter'], { cfg });
    assert.ok(!/refusing to guess/.test(or.err + or.out));
    // The TUI warns instead of refusing.
    assert.match(src('src/cli.ts'), /if \(routeRisk\) Object\.defineProperty\(cfg, 'projectWarnings'/);
  } finally { m.stop(); }
});
