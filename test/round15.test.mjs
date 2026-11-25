// Round 15: with text in the input box, ↑/↓ only moves the highlight:
// the footer stays 'Enter queues your text', y/a/n type, Enter queues (B46). There is no separate ↑/↓-with-text state.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r15-'));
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
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2'], keyEnv: 'R15_MOCKKEY' } }, ...more });
process.env.R15_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r15\n'); return d; };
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

const FOOT = {
  fresh: 'y / a / n · or ↑↓ then Enter · Esc reject · other keys type',
  text: 'Enter queues your text (it does not answer) · Esc reject',
  typed: 'you typed: press ↑↓ first, then y / a / n or Enter · Esc reject',
};
const esc = (s) => s.replace(/[.*+?^${}()|[\]\\/]/g, '\\$&');
const plain = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '');
const oneLine = (s, text) => new RegExp(`│ ${esc(text)} *│`).test(plain(s));
/** The last footer drawn in a slice of output. */
const lastFoot = (s) => { let best = null, at = -1; for (const [n, f] of Object.entries(FOOT)) { const i = s.lastIndexOf(f); if (i > at) { at = i; best = n; } } return best; };

test('B46: ↑/↓ with text in the input box keeps the "Enter queues your text" hint; y types, Enter queues, nothing is answered', { timeout: 120000 }, async () => {
  const m = await mock();
  const t = await tui(m, 100);
  try {
    let k = t.mark();
    t.write('@tool bash {"command":"echo F > w.txt","description":"w"}'); await sleep(300); t.write('\r');
    assert.ok(await until(() => /Permission requested/.test(t.since(k)) && oneLine(t.since(k), FOOT.fresh), 30000), 'dialog open, fresh hint');
    await sleep(1000);
    k = t.mark(); await t.type('hello'); await sleep(800);
    assert.equal(lastFoot(t.since(k)), 'text', 'text in the box: Enter-queues hint');
    for (const [name, key] of [['Down', DOWN], ['Up', UP], ['Down', DOWN]]) {
      t.write(key); await sleep(600);
      // The footer does not change on ↑/↓ while text is in the box (Ink redraws only what changed), so check the last one drawn.
      assert.equal(lastFoot(t.out()), 'text', `${name} with text in the box: still the Enter-queues hint`);
      assert.ok(!t.out().includes('you typed: press'), `${name}: no typed hint while text is in the box`);
    }
    k = t.mark(); t.write('y'); await sleep(900);
    assert.equal(lastFoot(t.out()), 'text', 'y after ↑/↓ with text: still the Enter-queues hint');
    assert.ok(!existsSync(join(t.cwd, 'w.txt')), 'y after ↑/↓ with text did not approve');
    assert.match(t.out(), /helloy/, 'y was typed into the input box');
    k = t.mark(); t.write('\r'); await sleep(1200);
    assert.ok(oneLine(t.since(k), 'queued "helloy" (sends after this turn)'), 'Enter queued the text, did not answer');
    assert.ok(oneLine(t.since(k), FOOT.typed), 'box empty after typing: typed hint');
    assert.ok(!existsSync(join(t.cwd, 'w.txt')), 'Enter after ↑/↓ with text did not approve');
    k = t.mark(); t.write(DOWN); await sleep(600);
    assert.ok(oneLine(t.since(k), FOOT.fresh), 'box empty, ↑/↓ re-enables y / a / n');
    t.write('\x1b'); await sleep(1500);
    assert.ok(!existsSync(join(t.cwd, 'w.txt')), 'Esc rejected');
  } catch (e) { if (process.env.R15_DUMP) writeFileSync(`${process.env.R15_DUMP}.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
});
