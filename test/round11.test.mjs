// Round 11: typing during an approval dialog never answers it (B39);
// TUI model / effort / subagent changes say where they are saved and can be session-only (B40).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r11-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
const cfgm = await import('../dist/config.js');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;

// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
async function mock(extra = {}) {
  const port = await freePort();
  const log = join(root, `mock-${port}.log`);
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: log, MOCK_MODELS: 'mock-1,mock-2,mock-think', ...extra }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  return { port, log, url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
const byo = (url, more = {}) => ({ ...cfgm.DEFAULT_CONFIG, harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'ask', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2', 'mock-think'], keyEnv: 'R11_MOCKKEY', reasoning: ['mock-think'] } }, ...more });
process.env.R11_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r11\n'); return d; };
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const UP = '\x1b[A', DOWN = '\x1b[B';

/** A TUI under a pty with the mock as a BYO provider. Returns { home, cwd, write, type, out(), since(mark), stop }. */
async function tui(m, cfg = {}) {
  const cwd = repo();
  const home = mkdtempSync(join(root, 'home-'));
  writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url, cfg)));
  const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
  const c = ptySpawn(`${process.execPath} ${CLI}`, { cwd, env, stdio: ['pipe', 'pipe', 'pipe'] });
  let out = '';
  c.stdout.on('data', (b) => { out += b.toString(); });
  const t = {
    home, cwd, out: () => out, mark: () => out.length, since: (n) => out.slice(n),
    write: (s) => c.stdin.write(s),
    /** Type like a person: one key per write. */
    type: async (s) => { for (const ch of s) { c.stdin.write(ch); await sleep(15); } },
    stop: () => {
      const pid = spawnSync('pgrep', ['-P', String(c.pid), '-f', 'dist/cli.js'], { encoding: 'utf8' }).stdout.trim().split('\n')[0];
      if (pid) try { process.kill(Number(pid), 'SIGTERM'); } catch { /* gone */ }
      try { c.kill('SIGTERM'); } catch { /* done */ }
    },
  };
  assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
  await sleep(800);
  return t;
}
const send = async (t, line) => { t.write(line); await sleep(300); t.write('\r'); };

test('B39: main agent — text typed while an approval dialog is open is queued, never answers it; y after ↑/↓ approves', { timeout: 120000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try {
    const m1 = join(t.cwd, 'm1.txt'), m2 = join(t.cwd, 'm2.txt');
    await send(t, '@tool bash {"command":"echo M > m1.txt","description":"m1"}');
    assert.ok(await until(() => /echo M > m1\.txt/.test(t.out()) && /Esc reject/.test(t.out()), 30000), 'dialog for m1 open');
    await sleep(1000); // past the arm delay: the dialog is live
    let k = t.mark();
    await t.type('@tool bash {"command":"echo M > m2.txt","description":"m2"}'); // starts with neither y, a nor n... but contains them
    t.write('\r');
    await sleep(2500);
    assert.equal(existsSync(m1), false, 'Enter after typing did not approve m1');
    assert.equal(existsSync(m2), false);
    assert.match(t.since(k), /queued "@tool bash/, 'the typed message is shown as queued');
    assert.match(t.since(k), /1 queued/, 'status line counts it');
    assert.match(t.since(k), /Permission requested/, 'dialog still open');
    // Hotkeys after typing go to the input box too.
    k = t.mark();
    t.write('y'); await sleep(800);
    assert.equal(existsSync(m1), false, '"y" after typing is text, not an answer');
    t.write('\x7f'); await sleep(300); // backspace it
    t.write(DOWN); await sleep(200); t.write(UP); await sleep(300); // an explicit selection re-enables the hotkeys
    k = t.mark();
    t.write('y');
    assert.ok(await until(() => existsSync(m1), 20000), 'y after ↑/↓ with an empty input approves m1');
    // The queued message then runs and asks for m2. Wait for the dialog's own "$ echo …" row: the queued
    // message's text already contains "echo M > m2.txt".
    assert.ok(await until(() => /\$ echo M > m2\.txt/.test(t.since(k)) && /Esc reject/.test(t.since(k)), 30000), 'queued message sent after the turn; dialog for m2');
    await sleep(1000);
    t.write('y');
    assert.ok(await until(() => existsSync(m2), 20000), 'a first-key y approves m2');
    assert.equal(readFileSync(m1, 'utf8').trim(), 'M');
  } finally { t.stop(); m.stop(); }
});

test('B39: a line plus Enter arriving as one chunk (send-keys, fast typing), even before the dialog arms, is queued; plain Enter still confirms', { timeout: 120000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try {
    const m1 = join(t.cwd, 'c1.txt');
    await send(t, '@tool bash {"command":"echo C > c1.txt","description":"c1"}');
    assert.ok(await until(() => /Esc reject/.test(t.out()), 30000), 'dialog open');
    const k = t.mark();
    t.write('@tool bash {"command":"echo C > c2.txt","description":"c2"}\r'); // inside the arm window
    await sleep(1500);
    t.write('your answer: yes\r'); // after it armed
    await sleep(2500);
    assert.equal(existsSync(m1), false, 'neither chunk answered the dialog');
    assert.match(t.since(k), /2 queued/, 'both lines queued');
    t.write('\r'); await sleep(1000);
    assert.equal(existsSync(m1), false, 'a bare Enter after typing does not answer either');
    t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
    t.write('\r');
    assert.ok(await until(() => existsSync(m1), 20000), 'Enter after an explicit ↑/↓ with an empty input confirms Allow once');
  } finally { t.stop(); m.stop(); }
});

test('B39: subagent dialog — typed text is queued, the subagent command does not run until an explicit y', { timeout: 120000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try {
    const s1 = join(t.cwd, 's1.txt');
    const sub = '@tool bash {\\"command\\":\\"echo S > s1.txt\\",\\"description\\":\\"s1\\"}\\n\\n';
    await send(t, `@tool subagent {"prompt":"${sub}","description":"writer"}`);
    assert.ok(await until(() => /from subagent/.test(t.out()) && /echo S > s1\.txt/.test(t.out()), 40000), 'subagent dialog open');
    await sleep(1000);
    const k = t.mark();
    await t.type('@tool bash {"command":"echo S > s2.txt","description":"s2"}');
    t.write('\r');
    await sleep(2500);
    assert.equal(existsSync(s1), false, 'Enter after typing did not approve the subagent command');
    assert.match(t.since(k), /queued "@tool bash/);
    assert.match(t.since(k), /from subagent/, 'subagent dialog still open');
    t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
    t.write('y');
    assert.ok(await until(() => existsSync(s1), 30000), 'explicit y approves the subagent command');
  } finally { t.stop(); m.stop(); }
});

test('B40: /subagents, /subagent-effort, /model and /effort say where they save; --session leaves the global config alone', { timeout: 120000 }, async () => {
  const app = await import('../dist/tui/App.js');
  assert.deepEqual(app.sessionArg('fakebyo:mock-2 --session'), ['fakebyo:mock-2', true]);
  assert.deepEqual(app.sessionArg('--session high'), ['high', true]);
  assert.deepEqual(app.sessionArg('mock-2'), ['mock-2', false]);
  const m = await mock();
  const t = await tui(m);
  const file = join(t.home, 'config.json');
  const conf = () => JSON.parse(readFileSync(file, 'utf8'));
  const run = async (line, re) => { const k = t.mark(); await send(t, line); assert.ok(await until(() => re.test(t.since(k).replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '').replace(/\s+/g, ' ')), 20000), `${line}: ${JSON.stringify(t.since(k).replace(/\x1b\[[0-9;?]*[A-Za-z]/g, "").slice(-1500))}`); await sleep(600); };
  try {
    // Session only: nothing in the global config changes.
    await run('/subagents fakebyo:mock-2 --session', /subagent_model → fakebyo:mock-2 · this session only \(global default unchanged\)/);
    await run('/subagent-effort high --session', /subagent_effort → high · this session only/);
    await run('/model mock-think --session', /model → mock-think \(fakebyo\) · this session only/);
    await run('/effort high --session', /reasoning effort → high · this session only/);
    let c = conf();
    assert.equal(c.model, 'mock-1', 'model unchanged on disk');
    assert.notEqual(c.effort, 'high', 'effort unchanged on disk');
    assert.deepEqual(c.subagentModel, { mode: 'fixed', model: 'fakebyo:mock-1' }, 'subagent model unchanged on disk');
    assert.notEqual(c.subagentEffort?.level ?? c.subagentEffort?.effort, 'high');
    assert.ok(!JSON.stringify(c.subagentEffort ?? {}).includes('high'), JSON.stringify(c.subagentEffort));
    assert.match(t.out().replace(/\x1b\[[0-9;?]*[A-Za-z]/g, ''), /mock-think \(high\) · sub fakebyo:mock-2/, 'the live session uses them'); // the prompt box border: model (effort) · sub …
    // A later mode switch (which persists) still does not leak the session-only model.
    await run('/plan', /PLAN|plan/i);
    assert.equal(conf().model, 'mock-1');
    // Plain forms save as the default and say so.
    await run('/subagents fakebyo:mock-2', /subagent_model → fakebyo:mock-2 · saved as default \(global config .*config\.json; --session for this session only\)/);
    await run('/model fakebyo:mock-2', /model → mock-2 \(fakebyo\) · saved as default \(global config/);
    assert.match(t.out().replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '').slice(-600), /sub effort high/, 'a saved change of another setting keeps the session-only subagent effort');
    c = conf();
    assert.equal(c.model, 'mock-2');
    assert.ok(!JSON.stringify(c.subagentEffort ?? {}).includes('high'), 'still not on disk');
    assert.deepEqual(c.subagentModel, { mode: 'fixed', model: 'fakebyo:mock-2' });
    // The picker says which one it is.
    let k = t.mark(); await send(t, '/model --session');
    assert.ok(await until(() => /Model · fakebyo · this session only/.test(t.since(k).replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '')), 10000), 'picker title (session)');
    t.write('\x1b'); await sleep(500);
    k = t.mark(); await send(t, '/model');
    assert.ok(await until(() => /saved as default \(\/model --session for this session only\)/.test(t.since(k).replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '').replace(/\s+/g, ' ')), 10000), 'picker title (default)');
    t.write('\x1b'); await sleep(300);
  } finally { t.stop(); m.stop(); }
});
