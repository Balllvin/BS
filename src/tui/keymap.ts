/**
 * Keys and navigation (r20), in one place: the shortcut table the Ctrl+. overlay and the footer read from, and the
 * pure helpers the input handler uses (multi-line cursor moves, prompt history, chat selection and scrolling).
 *
 * Focus works like a two-pane pager: the prompt (default) or the chat. Tab moves between them; in the chat ↑/↓
 * select a block, ←/→ or Enter fold it, o opens it, Space / Esc / any letter goes back to the prompt.
 */

export type Focus = 'prompt' | 'chat';
export type When = 'any' | 'prompt' | 'chat' | 'busy' | 'dashboard' | 'mouse';
export interface Binding { keys: string; action: string; when: When; group: string }

export const KEYMAP: Binding[] = [
  { group: 'Essentials', keys: 'Enter', action: 'send the prompt (queues while a turn runs; Enter again sends the queued one)', when: 'prompt' },
  { group: 'Essentials', keys: 'Ctrl+O', action: 'send now: stop the turn and send the draft, or the queued prompt', when: 'prompt' },
  { group: 'Essentials', keys: 'Tab', action: 'move focus between prompt and chat', when: 'any' },
  { group: 'Essentials', keys: 'Ctrl+C', action: 'clear the prompt, else stop the turn', when: 'any' },
  { group: 'Essentials', keys: 'Ctrl+X', action: 'stop the running turn (shortcuts when idle)', when: 'busy' },
  { group: 'Essentials', keys: 'Esc', action: 'close a menu · Esc Esc clears the prompt', when: 'any' },
  { group: 'Essentials', keys: 'Shift+Tab', action: 'cycle mode (ask / plan / auto / always-approve)', when: 'any' },
  { group: 'Essentials', keys: 'Ctrl+P', action: 'command palette', when: 'any' },
  { group: 'Essentials', keys: 'Ctrl+. · Ctrl+X · ?', action: 'this list (? from the chat)', when: 'any' },
  { group: 'Essentials', keys: 'F2', action: 'settings', when: 'any' },
  { group: 'Essentials', keys: 'Ctrl+D', action: 'quit (empty prompt)', when: 'prompt' },
  { group: 'Essentials', keys: 'Ctrl+Q', action: 'quit', when: 'any' },
  { group: 'Agents', keys: 'Ctrl+\\', action: 'dashboard: this session, its subagents, saved sessions', when: 'any' },
  { group: 'Agents', keys: 'Ctrl+[ / Ctrl+]', action: 'previous / next subagent block', when: 'any' },
  { group: 'Chat', keys: '↑ / ↓ · k / j', action: 'select previous / next block (g / G: first / last)', when: 'chat' },
  { group: 'Chat', keys: 'Shift+← / Shift+→', action: 'previous / next turn (your prompts)', when: 'chat' },
  { group: 'Chat', keys: '← / → · h / l', action: 'collapse / expand the selected block', when: 'chat' },
  { group: 'Chat', keys: 'Enter', action: 'fold / unfold the selected block (a message opens full screen)', when: 'chat' },
  { group: 'Chat', keys: 'o', action: 'open the selected block full screen', when: 'chat' },
  { group: 'Chat', keys: 'Space · Esc · Tab · typing', action: 'back to the prompt', when: 'chat' },
  { group: 'Chat', keys: 'PgUp / PgDn · Ctrl+U / Ctrl+D', action: 'scroll a page / half a page', when: 'any' },
  { group: 'Chat', keys: 'Ctrl+E', action: 'show / hide all thinking', when: 'any' },
  { group: 'Prompt', keys: '↑ / ↓', action: 'move between lines, then through history', when: 'prompt' },
  { group: 'Prompt', keys: '\\ then Enter', action: 'newline', when: 'prompt' },
  { group: 'Prompt', keys: 'Ctrl+S', action: 'stash the draft, or restore it on an empty prompt', when: 'prompt' },
  { group: 'Prompt', keys: 'Ctrl+A / Ctrl+U / Ctrl+K / Ctrl+W', action: 'start of line / delete to start / to end / word', when: 'prompt' },
  { group: 'Prompt', keys: 'Ctrl+V', action: 'paste an image from the clipboard', when: 'prompt' },
  { group: 'Prompt', keys: '!', action: 'run a shell command (empty prompt)', when: 'prompt' },
  { group: 'Mouse', keys: 'click', action: 'select a block and expand / collapse it; click the prompt to type', when: 'mouse' },
  { group: 'Mouse', keys: 'wheel', action: 'scroll the chat', when: 'mouse' },
  { group: 'Mouse', keys: 'Shift+drag', action: 'select text (iTerm2: Option+drag · Apple Terminal: Fn+drag)', when: 'mouse' },
  { group: 'Panels', keys: 'Ctrl+T', action: 'show the plan', when: 'any' },
  { group: 'Panels', keys: 'Shift+Tab', action: 'always-approve is one step of the mode cycle', when: 'any' },
  { group: 'Panels', keys: 'Ctrl+N / Ctrl+R', action: 'new session / resume a session', when: 'any' },
];

export interface HintCtx { focus: Focus; busy: boolean; queued?: boolean; dashboard?: boolean; hasSubagents?: boolean; draft?: boolean; selected?: boolean }

/** The contextual shortcuts bar under the prompt: the few keys that matter right now. */
export function footerHints(c: HintCtx): string[] {
  if (c.dashboard) return ['↑↓:select', 'Enter:open', 'Ctrl+X:stop', 'Esc:close', 'Ctrl+\\:back'];
  const h: string[] = ['Ctrl+\\:dashboard'];
  if (c.hasSubagents) h.push('Ctrl+[/]:prev/next agent');
  if (c.busy || c.queued) h.push('Ctrl+O:send now');
  if (c.busy) h.push('Ctrl+X:stop');
  if (c.focus === 'chat') h.push('↑↓:select', 'Enter:fold', 'o:open', 'Space:prompt');
  else { h.push('Tab:chat'); if (c.draft) h.push(c.busy ? 'Enter:queue' : 'Enter:send'); else h.push('↑:history'); }
  h.push('Ctrl+.:shortcuts');
  return h;
}

/** Line and column of `cursor` in multi-line text (logical lines, split on \n). */
export function lineCol(text: string, cursor: number): { line: number; col: number; lines: string[] } {
  const lines = text.split('\n');
  let at = 0;
  for (let i = 0; i < lines.length; i++) {
    if (cursor <= at + lines[i].length) return { line: i, col: cursor - at, lines };
    at += lines[i].length + 1;
  }
  return { line: lines.length - 1, col: lines[lines.length - 1].length, lines };
}

/**
 * Cursor one line up (-1) or down (+1), keeping the column; null on the first / last line.
 * `width` soft-wraps each logical line into rows of that many columns. ponytail: character stride, not
 * promptRender word-wrap or display width — switch if arrows must follow the row on screen.
 */
export function verticalMove(text: string, cursor: number, dir: -1 | 1, width?: number): number | null {
  const w = width && width > 0 ? Math.floor(width) : 0;
  if (w < 1) {
    const { line, col, lines } = lineCol(text, cursor);
    const to = line + dir;
    if (to < 0 || to >= lines.length) return null;
    let at = 0;
    for (let i = 0; i < to; i++) at += lines[i].length + 1;
    return at + Math.min(col, lines[to].length);
  }
  const pos = Math.max(0, Math.min(cursor, text.length));
  const rows = visualRows(text, w);
  let i = 0;
  while (i < rows.length - 1 && pos > rows[i].end) i++;
  const col = pos - rows[i].start;
  const to = i + dir;
  if (to < 0 || to >= rows.length) return null;
  const row = rows[to];
  return row.start + Math.min(col, row.end - row.start);
}

/** Inclusive cursor range of each visual row. A logical line of length L has max(1, ceil(L / width)) rows. */
function visualRows(text: string, width: number): { start: number; end: number }[] {
  const rows: { start: number; end: number }[] = [];
  let at = 0;
  for (const line of text.split('\n')) {
    const n = Math.max(1, Math.ceil(line.length / width));
    for (let r = 0; r < n; r++) {
      const start = at + r * width;
      rows.push({ start, end: r === n - 1 ? at + line.length : start + width - 1 });
    }
    at += line.length + 1;
  }
  return rows;
}

/** The wrapped row the cursor is on (0-based), and how many rows the text takes, at `width` text columns. */
export function cursorRow(text: string, cursor: number, width: number): { row: number; rows: number } {
  const rows = visualRows(text, Math.max(1, Math.floor(width)));
  const pos = Math.max(0, Math.min(cursor, text.length));
  let i = 0;
  while (i < rows.length - 1 && pos > rows[i].end) i++;
  return { row: i, rows: rows.length };
}

/** The first row a box of `height` rows shows: it moves only as far as needed to keep the cursor's row in view. */
export function promptWindow(top: number, row: number, rows: number, height: number): number {
  let t = top;
  if (row < t) t = row;
  if (row >= t + height) t = row - height + 1;
  return Math.max(0, Math.min(t, rows - height));
}

/** Option+Backspace / Ctrl+W: the text with the word before the cursor (and the spaces after it) removed. */
export function deleteWordBefore(text: string, cursor: number): { text: string; cursor: number } {
  const before = text.slice(0, cursor).replace(/[^\s]+\s*$|\s+$/, '');
  return { text: before + text.slice(cursor), cursor: before.length };
}

/** Ctrl+U / Cmd+Backspace: delete from the start of the cursor's line to the cursor (at a line start, the newline). */
export function deleteLineBefore(text: string, cursor: number): { text: string; cursor: number } {
  const start = text.lastIndexOf('\n', cursor - 1) + 1;
  const from = start === cursor && cursor > 0 ? cursor - 1 : start;
  return { text: text.slice(0, from) + text.slice(cursor), cursor: from };
}

export interface HistState { input: string; cursor: number; histIdx: number; draft: string }
/**
 * ↑ / ↓ in the prompt. Inside multi-line text they move the cursor (visual rows when `width` is passed); on the
 * first line ↑ goes to the start of the draft, then into history (older); on the last line ↓ goes back toward
 * the newest entry and finally the draft that was there before browsing. Returns null when the key does nothing
 * here (no history, nothing to move).
 */
/** Display columns of one character. Wide letters take two. */
function cellWidth(ch: string): number {
  const c = ch.codePointAt(0) ?? 0;
  if (c < 0x1100) return 1;
  return (c <= 0x115f || c === 0x2329 || c === 0x232a || (c >= 0x2e80 && c <= 0xa4cf && c !== 0x303f) || (c >= 0xac00 && c <= 0xd7a3) || (c >= 0xf900 && c <= 0xfaff) || (c >= 0xfe10 && c <= 0xfe19) || (c >= 0xfe30 && c <= 0xfe6f) || (c >= 0xff00 && c <= 0xff60) || (c >= 0xffe0 && c <= 0xffe6) || (c >= 0x1f300 && c <= 0x1f64f) || (c >= 0x20000 && c <= 0x3fffd)) ? 2 : 1;
}

/**
 * Click in the visible prompt → text offset. `line` is a row in the last `visible` wrapped rows.
 * `col` is a text column after the prompt glyph. Wide characters count as two columns.
 */
export function clickOffset(text: string, width: number, line: number, col: number, visible = 6, top?: number): number {
  const w = Math.max(1, Math.floor(width));
  const rows = visualRows(text, w);
  // `top`: the first wrapped row the box shows (it scrolls with the cursor); without it, the last `visible` rows.
  const shown = top === undefined ? rows.slice(-visible) : rows.slice(top, top + visible);
  const row = shown[Math.max(0, Math.min(line, shown.length - 1))];
  if (!row) return 0;
  let at = row.start;
  let used = 0;
  const end = row.end;
  while (at < text.length && at <= end && used < col) {
    const ch = text[at];
    if (ch === undefined || ch === '\n') break;
    const cw = cellWidth(ch);
    if (used + cw > col) break;
    used += cw;
    at++;
  }
  return Math.min(at, text.length);
}

export function historyKey(s: HistState, dir: 'up' | 'down', history: string[], width?: number): HistState | null {
  const v = verticalMove(s.input, s.cursor, dir === 'up' ? -1 : 1, width);
  if (v !== null) return { ...s, cursor: v };
  if (dir === 'up') {
    const browsing = s.histIdx >= 0;
    if (!browsing && s.input && s.cursor > 0) return { ...s, cursor: 0 };
    if (s.histIdx + 1 >= history.length) return browsing && s.cursor > 0 ? { ...s, cursor: 0 } : null;
    const i = s.histIdx + 1;
    return { input: history[i], cursor: history[i].length, histIdx: i, draft: browsing ? s.draft : s.input };
  }
  if (s.histIdx < 0) return s.cursor < s.input.length ? { ...s, cursor: s.input.length } : null;
  const i = s.histIdx - 1;
  const v2 = i < 0 ? s.draft : history[i];
  return { input: v2, cursor: v2.length, histIdx: i, draft: i < 0 ? '' : s.draft };
}

/** Where each transcript line came from: owners[i] is the entry index of line i; starts / ends per entry. */
export interface LineMap { owners: number[]; starts: number[]; ends: number[] }
export function lineMap(counts: number[]): LineMap {
  const owners: number[] = [], starts: number[] = [], ends: number[] = [];
  counts.forEach((n, i) => { starts.push(owners.length); for (let k = 0; k < n; k++) owners.push(i); ends.push(owners.length); });
  return { owners, starts, ends };
}

/** The window shown for `scroll` lines up from the bottom. */
export function viewWindow(total: number, bodyH: number, scroll: number): { start: number; end: number; scroll: number } {
  const sc = Math.max(0, Math.min(scroll, Math.max(0, total - bodyH)));
  const end = total - sc;
  return { start: Math.max(0, end - bodyH), end, scroll: sc };
}

/** The scroll (lines from the bottom) that brings lines [a, b) into a window of bodyH lines, moving as little as possible. */
export function scrollToShow(a: number, b: number, total: number, bodyH: number, scroll: number): number {
  const w = viewWindow(total, bodyH, scroll);
  if (b - a >= bodyH || a < w.start) return Math.max(0, total - Math.min(total, a + bodyH));
  if (b > w.end) return Math.max(0, total - b);
  return w.scroll;
}

/** The entry under terminal row y (1-based), or null: blank separator rows and rows outside the chat are no block. */
export function entryAtRow(y: number, bodyTop: number, visStart: number, visLen: number, map: LineMap, blank: (lineIdx: number) => boolean): number | null {
  const r = y - bodyTop;
  if (r < 0 || r >= visLen) return null;
  const idx = visStart + r;
  if (idx >= map.owners.length || blank(idx)) return null;
  return map.owners[idx];
}

/** The next index from `from` in direction `dir` that satisfies `ok`, or null. */
export function stepIndex(n: number, from: number | null, dir: -1 | 1, ok: (i: number) => boolean = () => true): number | null {
  let i = from === null ? (dir < 0 ? n : -1) : from;
  for (;;) { i += dir; if (i < 0 || i >= n) return null; if (ok(i)) return i; }
}

/** The double-Esc window (ms) for clearing a non-empty prompt. */
export const ESC_ESC_MS = 800;

/**
 * The block under a click at terminal row `y` (1-based). The chat's first row is terminal row `bodyTop` and shows
 * transcript row `start` (the scroll position), so the same screen row maps to a different block once scrolled.
 */
export function blockAtClick<S extends { start: number; end: number }>(y: number, bodyTop: number, start: number, visLen: number, spans: readonly S[]): S | undefined {
  const row = y - bodyTop;
  if (row < 0 || row >= visLen) return undefined;
  const line = start + row;
  let lo = 0, hi = spans.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    if (line < spans[mid].start) hi = mid - 1; else if (line >= spans[mid].end) lo = mid + 1; else return spans[mid];
  }
  return undefined;
}
