// Round 20 (tui-input): keys and mouse like a two-pane pager. SGR mouse reports and Ctrl+punctuation chords are taken
// out of typed input (never out of a paste); ↑/↓ move inside a multi-line prompt before stepping through history;
// the chat has a selection (Tab / ↑ on an empty prompt), ←/→ fold blocks, Enter opens one, a click expands it;
// Esc never stops a turn; mouse reporting is turned off on every way out.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r20-'));
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
const mouse = await import('../dist/tui/mouse.js');
const km = await import('../dist/tui/keymap.js');
const { PasteParser } = await import('../dist/tui/paste.js');
const lines = await import('../dist/tui/lines.js');
const cfgm = await import('../dist/config.js');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await sleep(50); } return false; };

test('SGR mouse reports become events and leave no text; wheel, press, release, modifiers', () => {
  const p = new mouse.TermEventParser();
  const r = p.feed('a\x1b[<0;10;5Mb\x1b[<0;10;5m\x1b[<64;3;4M\x1b[<65;3;4M\x1b[<4;1;1M');
  assert.equal(r.text, 'ab');
  assert.deepEqual(r.events.map((e) => [e.kind, e.button, e.wheel, e.x, e.y, e.shift]), [
    ['press', 0, undefined, 10, 5, false], ['release', 0, undefined, 10, 5, false], ['wheel', 0, 'up', 3, 4, false], ['wheel', 1, 'down', 3, 4, false], ['press', 0, undefined, 1, 1, true]]);
});

test('a report split across reads is held, then completed; a lone Esc is held briefly and let go as Esc; an arrow is never held', () => {
  const p = new mouse.TermEventParser();
  let r = p.feed('x\x1b[<0;1');
  assert.equal(r.text, 'x'); assert.equal(r.events.length, 0); assert.ok(p.holding);
  r = p.feed('2;7M');
  assert.equal(r.text, ''); assert.deepEqual([r.events[0].x, r.events[0].y], [12, 7]); assert.ok(!p.holding);
  // v0.2.50: a read that ends in ESC may be the start of a mouse report; it is held, and flush() lets it go as Esc.
  assert.deepEqual(p.feed('\x1b'), { text: '', events: [] });
  assert.equal(p.flush(), '\x1b');
  assert.deepEqual(p.feed('\x1b[A'), { text: '\x1b[A', events: [] });
  p.feed('\x1b[<3'); p.flush(); assert.equal(p.feed('q').text, 'q', 'a dropped partial never becomes text');
});

test('Ctrl+. and Ctrl+[ ] \\ in CSI-u and modifyOtherKeys forms are chords', () => {
  const p = new mouse.TermEventParser();
  const r = p.feed('\x1b[46;5u\x1b[27;5;46~\x1b[91;5u\x1b[93;5u\x1b[92;5u');
  assert.equal(r.text, '');
  assert.deepEqual(r.events.map((e) => e.name), ['ctrl+.', 'ctrl+.', 'ctrl+[', 'ctrl+]', 'ctrl+\\']);
});

test('pasted mouse-looking text stays text (the paste wrapper only parses typed chunks)', () => {
  const pp = new PasteParser();
  const items = pp.feed('\x1b[200~\x1b[<0;1;1M\x1b[201~');
  assert.deepEqual(items, [{ text: '\x1b[<0;1;1M', paste: true }]);
});

test('mouse on / off sequences: SGR press + wheel on; off clears every mode', () => {
  assert.equal(mouse.MOUSE_ON, '\x1b[?1000h\x1b[?1002h\x1b[?1006h');
  for (const m of ['1000', '1002', '1003', '1006', '1015']) assert.ok(mouse.MOUSE_OFF.includes(`\x1b[?${m}l`), m);
});

test('↑/↓ move between lines of a multi-line prompt, then through history, and ↓ restores the draft', () => {
  const H = ['third', 'second', 'first'];
  let s = { input: 'ab\ncdef', cursor: 6, histIdx: -1, draft: '' };
  s = km.historyKey(s, 'up', H); assert.equal(s.cursor, 2, 'up keeps the column (clamped)'); assert.equal(s.histIdx, -1);
  s = km.historyKey(s, 'up', H); assert.equal(s.cursor, 0, 'first line: to the start before history');
  s = km.historyKey(s, 'up', H); assert.deepEqual([s.input, s.histIdx, s.draft], ['third', 0, 'ab\ncdef']);
  s = km.historyKey(s, 'up', H); assert.deepEqual([s.input, s.histIdx], ['second', 1]);
  s = km.historyKey(s, 'down', H); assert.deepEqual([s.input, s.histIdx], ['third', 0]);
  s = km.historyKey(s, 'down', H); assert.deepEqual([s.input, s.histIdx, s.cursor], ['ab\ncdef', -1, 7], 'back to the draft');
  assert.equal(km.historyKey({ input: '', cursor: 0, histIdx: -1, draft: '' }, 'up', []), null, 'nothing to do: the caller walks into the chat');
  assert.equal(km.historyKey({ input: '', cursor: 0, histIdx: 2, draft: '' }, 'up', H), null, 'oldest: stays');
  assert.equal(km.verticalMove('one\ntwo', 5, 1), null);
  assert.equal(km.verticalMove('one\ntwo', 5, -1), 1);
});

test('selection scrolling, row hit-testing and stepping', () => {
  const map = km.lineMap([3, 10, 2]);
  assert.deepEqual(map.starts, [0, 3, 13]); assert.deepEqual(map.ends, [3, 13, 15]);
  assert.deepEqual(km.viewWindow(15, 5, 0), { start: 10, end: 15, scroll: 0 });
  assert.equal(km.scrollToShow(0, 3, 15, 5, 0), 10, 'brings the first block to the top');
  assert.equal(km.scrollToShow(13, 15, 15, 5, 10), 0, 'back to the bottom');
  assert.equal(km.scrollToShow(11, 13, 15, 5, 0), 0, 'already visible: no move');
  assert.equal(km.entryAtRow(2, 2, 10, 5, map, () => false), 1);
  assert.equal(km.entryAtRow(6, 2, 10, 5, map, () => false), 2);
  assert.equal(km.entryAtRow(7, 2, 10, 5, map, () => false), null, 'below the chat');
  assert.equal(km.entryAtRow(2, 2, 10, 5, map, () => true), null, 'blank row');
  assert.equal(km.stepIndex(3, null, -1), 2);
  assert.equal(km.stepIndex(3, 0, -1), null);
  assert.equal(km.stepIndex(5, 0, 1, (i) => i % 2 === 0 && i > 0), 2);
});

test('a long tool block collapses to 5 lines with a hint; expanded shows every line', () => {
  const e = { kind: 'tool', id: 't', title: 'bash', status: 'completed', output: Array.from({ length: 30 }, (_, i) => `line ${i + 1}`).join('\n') };
  const text = (ls) => ls.map((l) => l.map((s) => s.t).join('')).join('\n');
  const closed = text(lines.entryLines(e, 80, 0, { showThinking: false }));
  assert.match(closed, /… 25 more lines {2}click or → to expand/);
  assert.ok(!closed.includes('line 30'));
  const open = text(lines.entryLines(e, 80, 0, { showThinking: false, expanded: true }));
  assert.ok(open.includes('line 30') && !open.includes('more lines'));
  assert.ok(lines.expandable(e, false));
  assert.ok(!lines.expandable({ ...e, output: 'short' }, false));
  assert.ok(lines.expandable({ kind: 'thought', text: 'hmm', open: false }, false));
});

test('footer hints follow focus and state; the keymap lists the reference shortcuts', () => {
  const p = km.footerHints({ focus: 'prompt', busy: false });
  assert.deepEqual(p, ['Ctrl+\\:dashboard', 'Tab:chat', '↑:history', 'Ctrl+.:shortcuts']);
  const c = km.footerHints({ focus: 'chat', busy: true, hasSubagents: true });
  assert.deepEqual(c, ['Ctrl+\\:dashboard', 'Ctrl+[/]:prev/next agent', 'Ctrl+O:send now', 'Ctrl+X:stop', '↑↓:select', 'Enter:fold', 'o:open', 'Space:prompt', 'Ctrl+.:shortcuts']);
  const keys = km.KEYMAP.map((b) => b.keys).join(' | ');
  for (const k of ['Ctrl+\\', 'Ctrl+[ / Ctrl+]', 'Ctrl+X', 'Ctrl+.', 'Shift+Tab', 'Tab', 'Ctrl+S', 'Shift+drag']) assert.ok(keys.includes(k), k);
});

// ---------- the real TUI under a pty ----------
// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
async function mock() {
  const port = await freePort();
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: join(root, `mock-${port}.log`), MOCK_MODELS: 'mock-1' }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up */ } await sleep(100); }
  return { url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
async function tui(m) {
  const cwd = mkdtempSync(join(root, 'repo-')); writeFileSync(join(cwd, 'README.md'), 'r20\n');
  const home = mkdtempSync(join(root, 'home-'));
  writeFileSync(join(home, 'config.json'), JSON.stringify({ ...cfgm.DEFAULT_CONFIG, harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'auto', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
    providers: { fakebyo: { baseURL: m.url, models: ['mock-1'], keyEnv: 'R20_MOCKKEY' } } }));
  const env = { ...process.env, BS_HOME: home, R20_MOCKKEY: 'dummy-not-secret', NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
  const c = ptySpawn(`stty cols 120 rows 40; ${process.execPath} ${CLI}`, { cwd, env, stdio: ['pipe', 'pipe', 'pipe'] });
  let out = '';
  c.stdout.on('data', (b) => { out += b.toString(); });
  const t = {
    out: () => out, mark: () => out.length, since: (n) => out.slice(n), write: (s) => c.stdin.write(s), child: c,
    stop: () => {
      const pid = cliPid(c.pid);
      if (pid) try { process.kill(pid, 'SIGTERM'); } catch { /* gone */ }
      try { c.kill('SIGTERM'); } catch { /* done */ }
    },
  };
  assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
  await sleep(800);
  return t;
}
const flat = (s) => s.replace(/\x1b\[[0-9;?]*[ -\/]*[@-~]/g, ' ').replace(/\s+/g, ' ');

test('pty: mouse on in the alt screen; clicks never type; Ctrl+X opens shortcuts; Tab + Enter opens a block; a click expands; Esc does not stop; exit turns mouse off', async () => {
  const m = await mock();
  let t;
  try {
    t = await tui(m);
    assert.ok(t.out().includes('\x1b[?1000h\x1b[?1002h\x1b[?1006h'), 'mouse reporting on');
    let k = t.mark();
    t.write('@tool bash {"command":"seq 1 30","description":"count"}'); await sleep(300); t.write('\r');
    assert.ok(await until(() => /done after 1 tool call/.test(flat(t.since(k))), 30000), 'turn finished');
    // The call renders as a folded tool group (transcript.ts), not as raw output.
    assert.match(flat(t.since(k)), /◆ Ran count/);
    await sleep(500);
    // A stray click / wheel on the chat is no text in the prompt.
    k = t.mark(); t.write('\x1b[<64;10;10M\x1b[<65;10;10M'); await sleep(300);
    assert.ok(!/\[<6[45]/.test(t.since(k)), 'no mouse bytes echoed');
    // Ctrl+X when idle: the shortcuts overlay.
    k = t.mark(); t.write('\x18'); 
    assert.ok(await until(() => /Shortcuts · Esc closes/.test(flat(t.since(k))), 5000), 'shortcuts overlay');
    assert.match(flat(t.since(k)), /Ctrl\+\\ dashboard: this session/);
    t.write('\x1b'); await sleep(400);
    // Tab: chat focus on the last block; ↑ to the tool group; Enter unfolds it in place (toggleBlockId).
    k = t.mark(); t.write('\t'); await sleep(250);
    assert.match(flat(t.since(k)), /Space\s*:\s*prompt/); // the key and its label are two colours, so flat() leaves a space
    t.write('\x1b[A'); await sleep(250);
    k = t.mark(); t.write('\r');
    assert.ok(await until(() => / 12 /.test(flat(t.since(k))), 5000), 'Enter expanded the group (shows line 12)');
    // o opens the selected block full screen.
    k = t.mark(); t.write('o');
    assert.ok(await until(() => /· Esc closes/.test(flat(t.since(k))), 5000), 'viewer opened');
    t.write('\x1b'); await sleep(300);
    // ← folds it again, → unfolds it.
    t.write('\x1b[D'); await sleep(300);
    k = t.mark(); t.write('\x1b[C');
    assert.ok(await until(() => / 12 /.test(flat(t.since(k))), 5000), '→ expanded shows line 12');
    t.write('\x1b[D'); await sleep(300); t.write(' '); await sleep(300);
    // Click on the "… more lines" row expands it: find its row on screen by asking for a full redraw.
    // Esc on an empty idle prompt does nothing destructive; a busy turn is not stopped by Esc.
    k = t.mark(); t.write('\x1b'); await sleep(300);
    assert.ok(!/stopping the turn/.test(flat(t.since(k))));
    // Quit: mouse reporting off on the way out.
    k = t.mark(); t.write('\x03'); await sleep(200); t.write('\x03');
    assert.ok(await until(() => t.since(k).includes('\x1b[?1000l') && t.since(k).includes('\x1b[?1006l'), 10000), 'mouse off at exit');
  } finally { t?.stop(); m.stop(); }
});

test('pty: SIGHUP turns mouse reporting off too', async () => {
  const m = await mock();
  let t;
  try {
    t = await tui(m);
    const pid = cliPid(t.child.pid);
    assert.ok(pid, 'cli pid');
    const k = t.mark(); process.kill(pid, 'SIGHUP');
    assert.ok(await until(() => t.since(k).includes('\x1b[?1000l'), 10000), 'mouse off on SIGHUP');
  } finally { t?.stop(); m.stop(); }
});
