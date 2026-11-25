/**
 * Fullscreen chat scrolling (tui-scroll): the absolute, diffed repaint on the alternate screen, SGR mouse
 * reports, the scroll state behind ChatViewport, Home/End decoding and the terminal restore sequence.
 * Isolated homes; this file never touches ~/.bs or ~/.dsh.
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { EventEmitter } from 'node:events';
import { PassThrough } from 'node:stream';

const root = mkdtempSync(join(tmpdir(), 'bs-tui-scroll-'));
process.env.BS_HOME = join(root, 'bshome');
process.env.BS_HARNESS_HOME = join(root, 'dsh');
after(() => rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));

const screen = await import('../dist/tui/screen.js');
const { TermEventParser: MouseParser, decodeMouse, termEvents: mouse } = await import('../dist/tui/mouse.js');
const vp = await import('../dist/tui/viewport.js');
const cv = await import('../dist/tui/ChatViewport.js');
const { pasteStdin } = await import('../dist/tui/paste.js');
const { homeEndKey } = await import('../dist/tui/App.js');
const { appendTextChunk } = await import('../dist/tui/lines.js');
const { default: React } = await import('react');
const { render } = await import('ink');

const strip = (s) => s.replace(/\x1b\[[0-9;?]*[A-Za-z]/g, '');

// ---- mouse ----
test('wheel reports become events and never reach the prompt as text', () => {
  const p = new MouseParser();
  const r = p.feed('a\x1b[<64;10;5Mb\x1b[<65;10;5Mc');
  assert.equal(r.text, 'abc');
  assert.deepEqual(r.events.map((e) => [e.kind, e.wheel, e.x, e.y]), [['wheel', 'up', 10, 5], ['wheel', 'down', 10, 5]]);
});

test('a report split across reads is held until it is complete', () => {
  const p = new MouseParser();
  const a = p.feed('hi\x1b[<64;1');
  assert.equal(a.text, 'hi');
  assert.equal(a.events.length, 0);
  const b = p.feed('2;3M!');
  assert.equal(b.text, '!');
  assert.deepEqual(b.events.map((e) => [e.kind, e.wheel, e.x, e.y]), [['wheel', 'up', 12, 3]]);
});

test('plain keys and Escape sequences pass through untouched', () => {
  const p = new MouseParser();
  for (const k of ['\x1b[A', '\x1b[5~', '\x1b[H', 'hello', '\x1b[1;5F']) assert.equal(p.feed(k).text, k, JSON.stringify(k));
  // A lone Esc is held (it may begin a mouse report) and comes out of flush() as Esc.
  assert.equal(p.feed('\x1b').text, '');
  assert.equal(p.flush(), '\x1b');
});

test('clicks decode with button and modifiers; motion is a drag, never a click', () => {
  assert.deepEqual(decodeMouse(0, 3, 4, 'M'), { type: 'mouse', kind: 'press', button: 0, x: 3, y: 4, shift: false, meta: false, ctrl: false });
  assert.equal(decodeMouse(2 | 4, 3, 4, 'm').kind, 'release');
  assert.equal(decodeMouse(2 | 4, 3, 4, 'm').shift, true);
  assert.equal(decodeMouse(32, 1, 1, 'M').kind, 'drag');
});

test('the TUI stdin strips mouse reports and broadcasts them', async () => {
  const real = Object.assign(new PassThrough(), { isTTY: true, setRawMode() {}, ref() {}, unref() {} });
  const stdin = pasteStdin(real);
  const got = [];
  const onEv = (e) => got.push(e);
  mouse.on('event', onEv);
  const typed = [];
  stdin.on('readable', () => { let c; while ((c = stdin.read()) !== null) typed.push(String(c)); });
  real.write('x\x1b[<65;2;2My');
  await new Promise((r) => setTimeout(r, 20));
  mouse.off('event', onEv);
  assert.equal(got.length, 1);
  assert.equal(got[0].kind, 'wheel');
  assert.equal(typed.join(''), 'xy');
});

// ---- scroll state ----
test('at the bottom the view follows the stream', () => {
  let s = vp.syncTotal(vp.SCROLL_START, 100, 20);
  s = vp.syncTotal(s, 130, 20);
  assert.equal(s.fromBottom, 0);
  assert.deepEqual(vp.windowOf(s, 20), { start: 110, end: 130 });
});

test('scrolled up, new rows do not move the view and count as unseen', () => {
  let s = vp.syncTotal(vp.SCROLL_START, 100, 20);
  s = vp.scrollBy(s, 30, 20);
  const before = vp.windowOf(s, 20);
  s = vp.syncTotal(s, 112, 20);
  assert.deepEqual(vp.windowOf(s, 20), before);
  assert.equal(s.unseen, 12);
  assert.equal(s.fromBottom, 42);
  // Scrolling down past the new rows counts them as seen; End clears everything.
  s = vp.scrollBy(s, -35, 20);
  assert.equal(s.fromBottom, 7);
  assert.equal(s.unseen, 7);
  s = vp.toBottom(s);
  assert.deepEqual([s.fromBottom, s.unseen], [0, 0]);
});

test('scrolling is clamped to the transcript', () => {
  let s = vp.syncTotal(vp.SCROLL_START, 50, 20);
  s = vp.scrollBy(s, 1000, 20);
  assert.equal(s.fromBottom, 30);
  assert.deepEqual(vp.windowOf(s, 20), { start: 0, end: 20 });
  assert.equal(vp.scrollBy(s, 5, 20), s, 'no new state at the top');
  assert.equal(vp.toTop(vp.syncTotal(vp.SCROLL_START, 10, 20), 20).fromBottom, 0, 'nothing to scroll when it fits');
  assert.equal(vp.pageRows(20), 18);
});

test('the scrollbar thumb tracks the position', () => {
  assert.equal(vp.thumbOf({ fromBottom: 0, total: 10, unseen: 0 }, 20), null);
  const bottom = vp.thumbOf({ fromBottom: 0, total: 200, unseen: 0 }, 20);
  const top = vp.thumbOf({ fromBottom: 180, total: 200, unseen: 0 }, 20);
  assert.equal(bottom[0] + bottom[1], 20);
  assert.equal(top[0], 0);
  assert.equal(top[1], 2);
});

test('the hint says new messages only when there are some', () => {
  assert.equal(cv.scrollHint({ fromBottom: 0, total: 9, unseen: 0 }), null);
  const text = (l) => l.map((s) => s.t).join('');
  assert.match(text(cv.scrollHint({ fromBottom: 9, total: 99, unseen: 3 })), /new messages/);
  assert.match(text(cv.scrollHint({ fromBottom: 9, total: 99, unseen: 0 })), /9 more lines below/);
});

test('a streamed token re-renders only the block it lands in', async () => {
  const { createTranscriptRenderer } = await import('../dist/tui/transcript.js');
  const { entryLines } = await import('../dist/tui/lines.js');
  const render = createTranscriptRenderer((e, w, t) => entryLines(e, w, t, { showThinking: false }));
  const o = { width: 60, tick: 0, now: 0, expanded: new Set() };
  let es = [{ kind: 'user', at: 0, text: 'q' }, { kind: 'assistant', open: false, text: 'old answer' }];
  es = appendTextChunk(es, 'assistant', 'new', 'm2');
  const a = cv.transcriptRows(es, o, render);
  es = appendTextChunk(es, 'assistant', ' token', 'm2');
  const b = cv.transcriptRows(es, o, render);
  assert.equal(b.reused, b.blocks - 1, 'every block but the streaming one reused');
  assert.ok(b.lines.length >= a.lines.length);
  assert.match(b.lines.map((l) => l.map((s) => s.t).join('')).join('\n'), /new token/);
  assert.equal(b.spans.length, b.blocks, 'one span per block, for clicks');
});

test('a click lands on the block drawn under it, scrolled or not', async () => {
  const { blockAtClick } = await import('../dist/tui/keymap.js');
  const spans = [{ id: 'user:0', start: 0, end: 2 }, { id: 'tools:a', start: 3, end: 4 }, { id: 'msg:2', start: 5, end: 40 }];
  // At the top: terminal row 2 is transcript row 0; row 5 is row 3 (the tool group); row 4 is the blank gap.
  assert.equal(blockAtClick(5, 2, 0, 20, spans)?.id, 'tools:a');
  assert.equal(blockAtClick(4, 2, 0, 20, spans), undefined);
  // Scrolled so the window starts at row 3: the tool group is now under terminal row 2.
  assert.equal(blockAtClick(2, 2, 3, 20, spans)?.id, 'tools:a');
  assert.equal(blockAtClick(1, 2, 3, 20, spans), undefined, 'the header is not chat');
  assert.equal(blockAtClick(30, 2, 3, 20, spans), undefined, 'below the chat is not chat');
});

// ---- the screen ----
test('frameRows drops Ink erase prefixes and the trailing newline, and never exceeds the screen', () => {
  const ink = '\x1b[2K\x1b[1A\x1b[2K\x1b[Gone\ntwo\nthree\n';
  assert.deepEqual(screen.frameRows(ink, 10), ['one', 'two', 'three']);
  assert.deepEqual(screen.frameRows(ink, 2), ['one', 'two']);
  assert.deepEqual(screen.frameRows('\x1b[2J\x1b[3J\x1b[Ha\nb\n', 5), ['a', 'b']);
});

test('diffFrame paints absolutely and only the rows that changed', () => {
  const first = screen.diffFrame(null, ['a', 'b', 'c'], 10, 3);
  assert.ok(first.startsWith('\x1b[H\x1b[2J'));
  assert.ok(!first.includes('\n'), 'no newline: the screen never scrolls');
  const next = screen.diffFrame(['a', 'b', 'c'], ['a', 'B', 'c'], 10, 3);
  assert.equal(next, '\x1b[2;1HB\x1b[0m\x1b[K');
  assert.equal(screen.diffFrame(['a'], ['a'], 10, 3), '');
  // A shorter frame clears the rows it no longer covers.
  assert.match(screen.diffFrame(['a', 'b', 'c'], ['a'], 10, 3), /\x1b\[2;1H\x1b\[0m\x1b\[2K\x1b\[3;1H\x1b\[0m\x1b\[2K/);
  // Rows past the bottom are never addressed.
  assert.ok(!screen.diffFrame(null, ['1', '2', '3', '4'], 10, 3).includes('\x1b[4;1H'));
});

test('no erase-to-end-of-line after a full-width row (it would eat the last cell)', () => {
  const full = 'x'.repeat(9) + '┃';
  assert.ok(!screen.diffFrame(['', ''], [full, 'y'], 10, 2).startsWith(`\x1b[1;1H${full}\x1b[0m\x1b[K`));
  assert.ok(screen.diffFrame(['', ''], [full, 'y'], 10, 2).includes(`\x1b[1;1H${full}\x1b[2;1H`));
});

function fakeTerm(cols, rows) {
  return Object.assign(new EventEmitter(), { columns: cols, rows, isTTY: true, write() { return true; } });
}

test('FullscreenOutput: repaints changed rows, full repaint after a resize, ignores bare erases', () => {
  const term = fakeTerm(20, 4);
  const painted = [];
  const out = new screen.FullscreenOutput(term, (s) => painted.push(s));
  let resized = 0;
  out.on('resize', () => resized++);
  out.write('a\nb\nc\nd\ne\n');
  assert.equal(strip(painted[0]).replace(/\x1b\[\?\d+[hl]/g, ''), 'abcd');
  out.write('\x1b[2K\x1b[1A\x1b[2K\x1b[1A\x1b[2K\x1b[1A\x1b[2K\x1b[Ga\nX\nc\nd\n');
  assert.ok(painted[1].includes('\x1b[2;1HX') && !painted[1].includes('\x1b[1;1H'));
  assert.ok(painted.every((p) => p.startsWith('\x1b[?2026h') && p.endsWith('\x1b[?2026l')), 'synchronized updates');
  out.write('\x1b[2K\x1b[1A\x1b[2K\x1b[G');
  out.write('\x1b[?25l'); // Ink hiding the cursor is not a (blank) frame
  out.write('\x1b[?25h');
  assert.equal(painted.length, 2);
  term.rows = 3;
  term.emit('resize');
  assert.equal(resized, 1);
  assert.equal(out.rows, 3);
  out.write('a\nX\nc\n');
  assert.ok(painted[2].includes('\x1b[2J'), 'full repaint after resize');
  out.invalidate();
  out.write('a\nX\nc\n');
  assert.ok(painted[3].includes('\x1b[2J'));
  out.dispose();
  assert.equal(term.listenerCount('resize'), 0);
});

test('Ink through FullscreenOutput: the chat fills exactly the screen and nothing scrolls', async () => {
  const term = fakeTerm(40, 12);
  let screenRows = new Array(12).fill('');
  const out = new screen.FullscreenOutput(term, (s) => {
    for (const m of s.matchAll(/\x1b\[(\d+);1H((?:(?!\x1b\[\d+;1H)[\s\S])*)/g)) screenRows[Number(m[1]) - 1] = strip(m[2]);
    assert.ok(!s.includes("\n"));
  });
  const stdin = Object.assign(new PassThrough(), { isTTY: true, setRawMode() {}, ref() {}, unref() {} });
  const lines = Array.from({ length: 2000 }, (_, i) => [{ t: `line ${i}` }]);
  let state = vp.syncTotal(vp.SCROLL_START, lines.length, 12);
  const el = () => React.createElement(cv.ChatViewport, { lines, state, width: 40, height: 12 });
  const app = render(el(), { stdout: out, stdin, patchConsole: false, exitOnCtrlC: false });
  await new Promise((r) => setTimeout(r, 60));
  assert.match(screenRows[11], /line 1999/);
  assert.match(screenRows[0], /line 1988/);
  state = vp.scrollBy(state, 100, 12);
  app.rerender(el());
  await new Promise((r) => setTimeout(r, 60));
  assert.match(screenRows[0], /line 1888/);
  assert.match(screenRows[11], /more lines below/);
  app.unmount();
  out.dispose();
});

// ---- keys and restore ----
test('Home/End in the forms terminals send', () => {
  for (const s of ['\x1b[H', '\x1bOH', '\x1b[1~', '\x1b[7~']) assert.deepEqual(homeEndKey(s), { which: 'home', mod: false }, JSON.stringify(s));
  for (const s of ['\x1b[F', '\x1bOF', '\x1b[4~', '\x1b[8~']) assert.deepEqual(homeEndKey(s), { which: 'end', mod: false }, JSON.stringify(s));
  assert.deepEqual(homeEndKey('\x1b[1;5H'), { which: 'home', mod: true });
  assert.deepEqual(homeEndKey('\x1b[1;2F'), { which: 'end', mod: true });
  assert.deepEqual(homeEndKey('\x1b[7^'), { which: 'home', mod: true });
  assert.equal(homeEndKey('\x1b[A'), null);
  assert.equal(homeEndKey('h'), null);
});

test('leaving the screen undoes everything entering it turned on', () => {
  const full = screen.leaveSequence({ alt: true, mouse: true });
  for (const part of ['\x1b[?2004l', screen.MOUSE_OFF, screen.CURSOR_SHOW, screen.ALT_OFF]) assert.ok(full.includes(part));
  assert.ok(full.indexOf(screen.MOUSE_OFF) < full.indexOf(screen.ALT_OFF));
  const inline = screen.leaveSequence({ alt: false, mouse: false });
  assert.ok(!inline.includes(screen.ALT_OFF) && !inline.includes(screen.MOUSE_OFF));
  assert.equal(screen.screenEntered(), false);
  screen.leaveScreen(); // idempotent with nothing entered
});
