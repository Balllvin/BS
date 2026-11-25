// Round 12 (v0.2.13): a message typed into an approval dialog that starts with y, a or n is text, not an answer.
// A first-key y / a / n answers only when no other printable key follows within approval_key_window_ms (250 ms).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r12-'));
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
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2', 'mock-think'], keyEnv: 'R12_MOCKKEY', reasoning: ['mock-think'] } }, ...more });
process.env.R12_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r12\n'); return d; };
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


const count = (s, re) => (s.match(re) || []).length;
const pongs = (t) => count(t.out(), /PONG from/g);

/** Runs the six cases against one kind of dialog. open(n) asks for a command that writes f<n>.txt and resolves once the dialog is live. */
async function sixCases(t, open, label) {
  const f = (n) => join(t.cwd, `f${n}.txt`);
  // 1-3: messages starting with a, y, n typed key by key (15 ms apart, inside the window) are text and get queued.
  const texts = [['add a test', 1], ['yes but check the path first', 2], ['no wait, use a temp dir', 3]];
  for (const [msg, n] of texts) {
    await open(n);
    const k = t.mark(), p = pongs(t);
    await t.type(msg);
    await sleep(800); // well past the window
    assert.equal(existsSync(f(n)), false, `${label}: typing "${msg}" did not approve`);
    assert.match(t.since(k), new RegExp(msg.slice(1, 8).replace(/[.*+?^${}()|[\]\\]/g, '\\$&')), `${label}: "${msg}" is in the input box`);
    t.write('\r'); await sleep(1500);
    assert.equal(existsSync(f(n)), false, `${label}: Enter after "${msg}" did not approve`);
    assert.match(t.since(k), new RegExp(`queued "${msg.slice(0, 10)}`), `${label}: "${msg}" queued`);
    assert.match(t.since(k), /Permission requested/, `${label}: dialog still open after "${msg}"`);
    t.write('\x1b'); // reject; the queued message then runs
    assert.ok(await until(() => pongs(t) > p, 30000), `${label}: queued "${msg}" sent after the turn`);
    await sleep(1000);
    assert.equal(existsSync(f(n)), false);
  }
  // 4: "a" as one pasted chunk with Enter never answers (and never grants allow-always).
  await open(4);
  let k = t.mark(); const p = pongs(t);
  t.write('a\r'); await sleep(1500);
  assert.equal(existsSync(f(4)), false, `${label}: pasted "a\\r" did not answer`);
  assert.match(t.since(k), /queued "a"/, `${label}: pasted "a\\r" queued as text`);
  t.write('\x1b');
  assert.ok(await until(() => pongs(t) > p, 30000)); await sleep(1000);
  // 5: a lone y approves once, after the window.
  await open(5);
  t.write('y'); await sleep(80);
  assert.equal(existsSync(f(5)), false, `${label}: lone y is held for the window`);
  assert.ok(await until(() => existsSync(f(5)), 20000), `${label}: lone y approves`);
  await sleep(1500);
  // 6: a lone n rejects.
  await open(6);
  k = t.mark();
  t.write('n');
  assert.ok(await until(() => /done after/.test(t.since(k)), 20000), `${label}: lone n answers (the turn finishes)`);
  await sleep(800);
  assert.equal(existsSync(f(6)), false, `${label}: lone n rejected`);
  // 7: a lone a allows always (last: later shell commands in this session would not ask).
  await open(7);
  k = t.mark();
  t.write('a');
  // v0.2.14 (B42): allow-always takes a second step, a y/N confirm with No preselected.
  assert.ok(await until(() => /Allow always for this session\? y\/N/.test(t.since(k)), 20000), `${label}: lone a asks to confirm`);
  await sleep(1000);
  assert.equal(existsSync(f(7)), false, `${label}: a alone does not approve`);
  t.write('y');
  assert.ok(await until(() => existsSync(f(7)), 20000), `${label}: a then y approves`);
}

test('v0.2.13: main agent — "add a test", "yes but", "no wait" and a pasted "a" are text; a lone y / n / a answers', { timeout: 240000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try {
    await sixCases(t, async (n) => {
      const k = t.mark();
      await send(t, `@tool bash {"command":"echo F > f${n}.txt","description":"f${n}"}`);
      assert.ok(await until(() => new RegExp(`echo F > f${n}\\.txt`).test(t.since(k)) && /Esc reject/.test(t.since(k)), 30000), `dialog for f${n}`);
      await sleep(1000);
    }, 'main');
  } catch (e) { if (process.env.R12_DUMP) writeFileSync(`${process.env.R12_DUMP}-main.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
});

test('v0.2.13: subagent dialog — the same six cases', { timeout: 300000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try {
    await sixCases(t, async (n) => {
      const k = t.mark();
      const sub = `@tool bash {\\"command\\":\\"echo F > f${n}.txt\\",\\"description\\":\\"f${n}\\"}\\n\\n`;
      await send(t, `@tool subagent {"prompt":"${sub}","description":"writer${n}"}`);
      assert.ok(await until(() => /from subagent/.test(t.since(k)) && new RegExp(`echo F > f${n}\\.txt`).test(t.since(k)), 40000), `subagent dialog for f${n}`);
      await sleep(1000);
    }, 'subagent');
  } catch (e) { if (process.env.R12_DUMP) writeFileSync(`${process.env.R12_DUMP}-sub.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
});

test('v0.2.13: approval_key_window_ms is configurable — with 1500 ms, "y" then "es" 700 ms later is still text', { timeout: 120000 }, async () => {
  assert.equal(cfgm.DEFAULT_CONFIG.approvalKeyWindowMs, 250);
  const def = cfgm.SETTINGS.find((d) => d.key === 'approval_key_window_ms');
  assert.ok(def && def.kind === 'int', 'approval_key_window_ms is a setting');
  const m = await mock();
  const t = await tui(m, { approvalKeyWindowMs: 1500 });
  try {
    const f = join(t.cwd, 'w1.txt');
    await send(t, '@tool bash {"command":"echo W > w1.txt","description":"w1"}');
    assert.ok(await until(() => /Esc reject/.test(t.out()), 30000)); await sleep(1000);
    const k = t.mark();
    t.write('y'); await sleep(700); await t.type('es');
    await sleep(2000);
    assert.equal(existsSync(f), false, 'y + es inside a 1500 ms window is text');
    assert.match(t.since(k), /yes/);
    t.write('\x15'); await sleep(200); t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
    t.write('y');
    await sleep(1000);
    assert.equal(existsSync(f), false, 'a lone y waits the full 1500 ms');
    assert.ok(await until(() => existsSync(f), 20000), 'then approves');
  } finally { t.stop(); m.stop(); }
});
