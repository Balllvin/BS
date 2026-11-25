// Round 23: keys that arrive in one chunk are split into single keys (Backspace and arrows edit instead of typing
// junk); a mouse report cut after its ESC never becomes text; the dashboard fits the screen (three rows a session)
// and its clicks land on the row they hit; the prompt box carries the model and mode in its bottom border.
import { test } from 'node:test';
import assert from 'node:assert/strict';

const paste = await import('../dist/tui/paste.js');
const mouse = await import('../dist/tui/mouse.js');
const dash = await import('../dist/tui/dashboard.js');
const tr = await import('../dist/tui/transcript.js');

test('a chunk of typing, Backspace and arrows splits into one key each', () => {
  assert.deepEqual(paste.splitKeys('hello\x7f\x7f\x1b[D\x1b[DX'), ['hello', '\x7f', '\x7f', '\x1b[D', '\x1b[D', 'X']);
  assert.deepEqual(paste.splitKeys('ab\r'), ['ab\r'], 'a typed line keeps its Enter');
  assert.deepEqual(paste.splitKeys('ab\x7f\r'), ['ab', '\x7f', '\r']);
  assert.deepEqual(paste.splitKeys('\x1b'), ['\x1b']);
  assert.deepEqual(paste.splitKeys('\x1bb'), ['\x1bb'], 'Alt+b stays one key');
  assert.deepEqual(paste.splitKeys('\x1b[3~\x1bOA'), ['\x1b[3~', '\x1bOA']);
  assert.deepEqual(paste.splitKeys('é ü 日本'), ['é ü 日本']);
});

test('a mouse report cut right after its ESC is held and becomes a mouse event, not text', () => {
  const p = new mouse.TermEventParser();
  const a = p.feed('x\x1b');
  assert.equal(a.text, 'x');
  assert.ok(p.holdingKey);
  const b = p.feed('[<0;12;5M');
  assert.equal(b.text, '');
  assert.equal(b.events.length, 1);
  assert.equal(b.events[0].kind, 'press');
});

test('a lone ESC that nothing follows is let go as the Esc key', () => {
  const p = new mouse.TermEventParser();
  assert.equal(p.feed('\x1b').text, '');
  assert.equal(p.flush(), '\x1b');
  p.feed('\x1b[<0;1');
  assert.equal(p.flush(), '', 'an unfinished report is dropped');
});

test('the dashboard list fits the screen: three rows a session', () => {
  assert.equal(dash.dashWindow(50), 13);
  assert.equal(dash.dashWindow(40), 10);
  assert.equal(dash.dashWindow(12), 1);
});

test('dashboard clicks: header row, a session title or folder row, the gap between rows, the box', () => {
  assert.equal(dash.dashHit(1, 40, 10), 'new');
  assert.equal(dash.dashHit(4, 40, 10), null, 'the gap above the first session');
  assert.equal(dash.dashHit(5, 40, 10), 0);
  assert.equal(dash.dashHit(6, 40, 10), 0);
  assert.equal(dash.dashHit(8, 40, 10), 1);
  assert.equal(dash.dashHit(37, 40, 10), 'input');
  assert.equal(dash.dashHit(5, 40, 0), null, 'no sessions');
});

test('the prompt box puts the model and mode in its bottom border, at full width', () => {
  const rows = tr.promptBox([[{ t: '❯ ' }, { t: 'hi' }]], 60, '#333', tr.statusSegs({ model: 'deepseek-v4.1-flash', effort: 'high', mode: 'auto' }));
  const text = rows.map((l) => l.map((s) => s.t).join(''));
  assert.equal(text.length, 3);
  for (const t of text) assert.equal([...t].length, 60, t);
  assert.match(text[0], /^╭─+╮$/);
  assert.match(text[1], /^│ ❯ hi +│$/);
  assert.match(text[2], /^╰─+ deepseek-v4\.1-flash \(high\) · auto ─╯$/);
});

test('a status wider than the box keeps its mode', () => {
  const rows = tr.promptBox([[{ t: '❯ ' }]], 30, '#333', tr.statusSegs({ provider: 'OpenRouter', model: 'some-very-long-model-name-here', effort: 'high', mode: 'auto' }));
  const last = rows[2].map((s) => s.t).join('');
  assert.equal([...last].length, 30, last);
  assert.match(last, /auto ─╯$/);
});

test('v0.2.51: a wheel report whose rest arrives after flush gave up is still a wheel notch, never "[<65;97;60M" text', () => {
  const p = new mouse.TermEventParser();
  assert.equal(p.feed('x\x1b[', 0).text, 'x');
  assert.equal(p.flush(20), '', 'ESC [ alone is not typed');
  const r = p.feed('<65;97;60M', 40);
  assert.equal(r.text, '');
  assert.equal(r.events[0].kind, 'wheel');
  p.feed('\x1b[<65;9', 100); assert.equal(p.flush(200), '');
  const r2 = p.feed('7;60Mok', 300);
  assert.equal(r2.text, 'ok');
  assert.deepEqual([r2.events[0].x, r2.events[0].y], [97, 60]);
});

test('v0.2.51: a busy event loop never lets the Esc timer split a mouse report into text', async () => {
  const { EventEmitter } = await import('node:events');
  const real = new EventEmitter(); real.pause = () => real; real.resume = () => real;
  const s = paste.pasteStdin(real);
  const got = [];
  s.on('readable', () => { let c; while ((c = s.read()) !== null) got.push(c); });
  const evs = [];
  const on = (e) => evs.push(e);
  mouse.termEvents.on('event', on);
  real.emit('data', 'x\x1b');
  setTimeout(() => real.emit('data', '[<65;97;60M'), 16);
  const until = Date.now() + 40; while (Date.now() < until) { /* a long render */ }
  await new Promise((r) => setTimeout(r, 80));
  mouse.termEvents.off('event', on);
  assert.deepEqual(got, ['x']);
  assert.equal(evs.length, 1);
  assert.equal(evs[0].kind, 'wheel');
});

test('v0.2.51: the prompt being answered stays pinned at the top while its reply scrolls under it', async () => {
  const { pinnedPrompt } = await import('../dist/tui/ChatViewport.js');
  const L = (t) => [{ t }];
  const lines = [L(''), L('❯ hi'), L(''), ...Array.from({ length: 40 }, (_, i) => L(`r${i}`))];
  const spans = [{ id: 'user:0', start: 0, end: 3, toggle: false }, { id: 'a:1', start: 3, end: 43, toggle: false }];
  assert.equal(pinnedPrompt(lines, spans, 0, 20), null, 'on screen: no pin');
  const p = pinnedPrompt(lines, spans, 10, 20);
  assert.equal(p.id, 'user:0');
  assert.deepEqual(p.rows.map((l) => l[0].t), ['', '❯ hi', '']);
  assert.equal(pinnedPrompt(lines, spans, 10, 6), null, 'a short chat gives no rows away');
  const tall = [...Array.from({ length: 10 }, (_, i) => L(`m${i}`)), ...lines.slice(3)];
  const p2 = pinnedPrompt(tall, [{ id: 'user:0', start: 0, end: 10, toggle: true }, { id: 'a:1', start: 10, end: 50, toggle: false }], 20, 30);
  assert.deepEqual(p2.rows.map((l) => l[0].t), ['m0', 'm1', 'm2', 'm3', 'm4', 'm9'], 'capped, keeping the bottom pad row');
});

test('v0.2.51: subagents: bscode asks its backend for 40 at once, and the harness app config gets the same limit', async () => {
  const { withSubagentLimit } = await import('../dist/sync.js');
  assert.equal(withSubagentLimit('', 40), '- id: subagent\n  config:\n    maxActiveSubagents: 40\n');
  const other = '- id: web\n  config:\n    fetch: true\n';
  assert.equal(withSubagentLimit(other, 40), `${other}- id: subagent\n  config:\n    maxActiveSubagents: 40\n`);
  const set = '- id: subagent\n  config:\n    maxDepth: 2\n    maxActiveSubagents: 8\n- id: web\n';
  assert.equal(withSubagentLimit(set, 40), '- id: subagent\n  config:\n    maxDepth: 2\n    maxActiveSubagents: 40\n- id: web\n');
  assert.equal(withSubagentLimit(withSubagentLimit(set, 40), 40), withSubagentLimit(set, 40), 'idempotent');
  assert.equal(withSubagentLimit('- id: subagent\n- id: web\n', 12), '- id: subagent\n  config:\n    maxActiveSubagents: 12\n- id: web\n');
});

test('v0.2.51: the backend patch raises the subagent limit to max_subagents', async () => {
  const h = await import('../dist/harness.js');
  const c = await import('../dist/config.js');
  const m = await import('../dist/modes.js').catch(() => null);
  const cfg = { ...c.DEFAULTS ?? c.defaultConfig?.() ?? {}, ...c.loadConfig() };
  const mode = m?.MODES?.[0] ?? m?.modeById?.(cfg.mode) ?? { id: 'ask', label: 'Ask' };
  const find = (p) => p.find((e) => e && e.id === 'subagent');
  assert.equal(find(h.buildPatch({ ...cfg, maxSubagents: 40 }, mode, process.cwd(), false)).config.maxActiveSubagents, 40);
  assert.equal(find(h.buildPatch({ ...cfg, maxSubagents: 0 }, mode, process.cwd(), false)).config.maxActiveSubagents, 40);
  assert.equal(find(h.buildPatch({ ...cfg, maxSubagents: 12 }, mode, process.cwd(), false)).config.maxActiveSubagents, 12);
});
