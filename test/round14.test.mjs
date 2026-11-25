// Round 14: SIGHUP turns bracketed paste off (B44); the approval
// footer is one line per state that fits 80 columns (B45).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r14-'));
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
const byo = (url, more = {}) => ({ harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'ask', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2'], keyEnv: 'R14_MOCKKEY' } }, ...more });
process.env.R14_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r14\n'); return d; };
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const UP = '\x1b[A', DOWN = '\x1b[B';
const pongs = (t) => (t.out().match(/PONG from/g) || []).length;

/** A TUI on a pty of the given width (stty sets the real terminal size). */
async function tui(m, cols = 120) {
  const cwd = repo();
  const home = mkdtempSync(join(root, 'home-'));
  assert.ok(home.startsWith(root) && existsSync(home), 'isolated BS_HOME');
  writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
  const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: String(cols), LINES: '40' };
  const c = ptySpawn(`stty cols ${cols} rows 40; ${process.execPath} ${CLI}`, { cwd, env, stdio: ['pipe', 'pipe', 'pipe'] });
  let out = '';
  let code = null;
  c.stdout.on('data', (b) => { out += b.toString(); });
  c.on('exit', (x) => { code = x; });
  const nodePid = () => cliPid(c.pid) ?? 0;
  const t = {
    home, cwd, child: c, out: () => out, mark: () => out.length, since: (n) => out.slice(n), code: () => code, nodePid,
    write: (s) => c.stdin.write(s),
    type: async (s) => { for (const ch of s) { c.stdin.write(ch); await sleep(15); } },
    stop: () => { const p = nodePid(); if (p) try { process.kill(p, 'SIGTERM'); } catch { /* gone */ } try { c.kill('SIGTERM'); } catch { /* done */ } },
  };
  assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
  await sleep(800);
  return t;
}
const sessionCount = (home, cwd) => {
  const r = spawnSync(process.execPath, [CLI, 'sessions', 'list', '--json'], { cwd, env: { ...process.env, BS_HOME: home, NO_COLOR: '1' }, encoding: 'utf8' });
  try { return JSON.parse(r.stdout).length; } catch { return /no sessions/.test(r.stdout) ? 0 : -1; }
};

test('B44: SIGHUP with the terminal still open turns bracketed paste off, exits 129, and saves or drops the session like the other signals', { timeout: 180000 }, async () => {
  const m = await mock();
  try {
    for (const withTurn of [false, true, false]) {
      const t = await tui(m);
      if (withTurn) { t.write('hello'); await sleep(300); t.write('\r'); assert.ok(await until(() => pongs(t) > 0, 30000), 'one turn done'); await sleep(1000); }
      const k = t.mark();
      assert.match(t.out(), /\x1b\[\?2004h/, 'bracketed paste on at start');
      const pid = t.nodePid(); assert.ok(pid, 'found the TUI pid');
      process.kill(pid, 'SIGHUP');
      assert.ok(await until(() => t.code() !== null, 20000), 'the TUI exited');
      const tail = t.since(k);
      assert.match(tail, /\x1b\[\?2004l/, `SIGHUP (${withTurn ? 'after a turn' : 'idle'}): bracketed paste off`);
      assert.ok(t.out().lastIndexOf('\x1b[?2004l') > t.out().lastIndexOf('\x1b[?2004h'), 'off is the last bracketed-paste code');
      assert.equal(t.code(), 129, 'exit 129');
      assert.equal(sessionCount(t.home, t.cwd), withTurn ? 1 : 0, withTurn ? 'the session with a turn is saved' : 'no empty session saved');
      t.stop();
    }
  } finally { m.stop(); }
});

const PS = '\x1b[200~', PE = '\x1b[201~';
const FOOT = {
  fresh: 'y / a / n · or ↑↓ then Enter · Esc reject · other keys type',
  text: 'Enter queues your text (it does not answer) · Esc reject',
  typed: 'you typed: press ↑↓ first, then y / a / n or Enter · Esc reject',
  confirm: 'y / n · or ↑↓ then Enter (No is selected) · Esc back · other keys type',
};
const esc = (s) => s.replace(/[.*+?^${}()|[\]\\/]/g, '\\$&');
/** The line is drawn whole, inside the dialog's borders, on one row. */
const plain = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '');
const oneLine = (s, text) => new RegExp(`│ ${esc(text)} *│`).test(plain(s));

for (const cols of [80, 100, 140]) {
  test(`B45: approval footer and notes fit on one line at ${cols} columns, one hint per state`, { timeout: 120000 }, async () => {
    const m = await mock();
    const t = await tui(m, cols);
    try {
      let k = t.mark();
      t.write('@tool bash {"command":"echo F > w.txt","description":"w"}'); await sleep(300); t.write('\r');
      assert.ok(await until(() => /Permission requested/.test(t.since(k)) && oneLine(t.since(k), FOOT.fresh), 30000), `${cols}: fresh footer on one line`);
      await sleep(1000);
      for (const [name, text] of Object.entries(FOOT)) if (name !== 'fresh') assert.ok(!t.since(k).includes(text), `${cols}: only the fresh hint shows`);
      k = t.mark(); await t.type('hello'); await sleep(800);
      assert.ok(oneLine(t.since(k), FOOT.text), `${cols}: footer with text in the box`);
      assert.ok(oneLine(t.since(k), 'typing goes to the input box'), `${cols}: note on one line`);
      k = t.mark(); t.write('\r'); await sleep(1000);
      assert.ok(oneLine(t.since(k), FOOT.typed), `${cols}: footer after Enter queued the text`);
      assert.ok(oneLine(t.since(k), 'queued "hello" (sends after this turn)'), `${cols}: queued note on one line`);
      k = t.mark(); t.write(PS + 'pasted' + PE); await sleep(800);
      assert.ok(oneLine(t.since(k), 'pasted text goes to the input box (a paste never answers)'), `${cols}: paste note on one line`);
      assert.ok(oneLine(t.since(k), FOOT.text), `${cols}: paste leaves text, Enter-queues hint`);
      t.write('\x15'); await sleep(300); t.write(DOWN); await sleep(200); t.write(UP); await sleep(500);
      k = t.mark(); t.write('a');
      assert.ok(await until(() => oneLine(t.since(k), FOOT.confirm), 20000), `${cols}: confirm footer on one line`);
      assert.ok(oneLine(t.since(k), 'a: asks "allow always?" next, unless you keep typing'), `${cols}: hold note on one line`);
      assert.ok(!t.since(k).includes(FOOT.fresh) || t.since(k).lastIndexOf(FOOT.confirm) > t.since(k).lastIndexOf(FOOT.fresh), `${cols}: the confirm hint replaces the dialog hint`);
      await sleep(1000);
      k = t.mark(); t.write('\r'); await sleep(1000);
      assert.ok(oneLine(t.since(k), 'not allowed always'), `${cols}: back note`);
      assert.ok(oneLine(t.since(k), FOOT.fresh), `${cols}: back to the dialog hint`);
      assert.ok(!existsSync(join(t.cwd, 'w.txt')), 'nothing approved');
    } catch (e) { if (process.env.R14_DUMP) writeFileSync(`${process.env.R14_DUMP}-${cols}.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
  });
}

test('B45: permFooter has one hint per state, each within 76 characters (80 columns less the dialog border)', async () => {
  const { permFooter } = await import('../dist/tui/App.js');
  const seen = new Set();
  for (const confirm of [false, true]) for (const typed of [false, true]) for (const inputEmpty of [false, true]) {
    const f = permFooter({ confirm, typed, inputEmpty });
    assert.ok([...f].length <= 76, `${f} fits`);
    seen.add(f);
  }
  assert.deepEqual([...seen].sort(), Object.values(FOOT).sort());
});
