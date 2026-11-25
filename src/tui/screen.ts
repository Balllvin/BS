/**
 * Fullscreen output for the TUI (v0.2.24).
 *
 * Ink's log-update repaints by erasing "the last N lines" relative to wherever the cursor is and then
 * writing the frame plus a newline. In a fullscreen app that is fragile: a frame as tall as the screen
 * scrolls it by one line, a frame taller than the screen makes Ink clear the whole terminal (and its
 * scrollback), and a resize (a window going fullscreen on a Mac) leaves the cursor somewhere the next
 * relative erase does not expect, so the app ends up drawn halfway down a half-empty screen.
 *
 * FullscreenOutput sits between Ink and the terminal. Ink still lays out and renders; every frame it
 * writes is taken apart into lines and painted at absolute positions (row 1..rows) on the alternate
 * screen: only the rows that changed are rewritten, nothing is ever written below the last row (so the
 * terminal never scrolls and nothing reaches its scrollback), each frame is wrapped in a synchronized
 * update (no flicker on terminals that support it), and a resize clears and repaints everything.
 */
import { EventEmitter } from 'node:events';
import { writeSync } from 'node:fs';
import stringWidth from 'string-width';
import { PASTE_OFF, PASTE_ON } from './paste.js';
import { MOUSE_OFF, MOUSE_ON, setMouse } from './mouse.js';

export const ALT_ON = '\x1b[?1049h';
export const ALT_OFF = '\x1b[?1049l';
export const CURSOR_HIDE = '\x1b[?25l';
export const CURSOR_SHOW = '\x1b[?25h';
export { MOUSE_ON, MOUSE_OFF };
const SYNC_BEGIN = '\x1b[?2026h';
const SYNC_END = '\x1b[?2026l';

/** Ink's own erase/clear prefixes: eraseLines (ESC[2K, ESC[1A, ESC[G) and clearTerminal (ESC[2J, ESC[3J, ESC[H, ESC c). */
const INK_ERASE = /^(?:\x1b\[2K|\x1b\[1A|\x1b\[G|\x1b\[2J|\x1b\[3J|\x1b\[H|\x1bc|\x1b\[0f)+/;

/** Escape sequences and nothing else. */
const CONTROL_ONLY = /^(?:\x1b\[[0-9;?]*[A-Za-z])+$/;

type Sink = (s: string) => void;

/** Split a frame Ink wrote into screen rows: no trailing newline, at most `rows` rows (the top ones win). */
export function frameRows(chunk: string, rows: number): string[] {
  const body = chunk.replace(INK_ERASE, '').replace(/\n$/, '');
  const lines = body.split('\n');
  return lines.slice(0, Math.max(1, rows));
}

/**
 * The escape string that turns `prev` (what is on screen) into `next`. Rows are 1-based, painted with an
 * absolute cursor move; a row narrower than the screen is finished with erase-to-end-of-line (never after
 * a full-width row, where the cursor sits on the last cell and ESC[K would erase it); rows below the new
 * frame are cleared.
 */
export function diffFrame(prev: string[] | null, next: string[], cols: number, rows: number): string {
  let out = '';
  if (!prev) out += '\x1b[H\x1b[2J';
  const n = Math.min(next.length, rows);
  for (let i = 0; i < n; i++) {
    if (prev && prev[i] === next[i]) continue;
    const line = next[i];
    out += `\x1b[${i + 1};1H` + line;
    if (stringWidth(line) < cols) out += '\x1b[0m\x1b[K';
  }
  if (prev && prev.length > n) for (let i = n; i < Math.min(prev.length, rows); i++) out += `\x1b[${i + 1};1H\x1b[0m\x1b[2K`;
  return out;
}

/**
 * A stdout stand-in for Ink in fullscreen mode. It forwards size and 'resize' from the real terminal and
 * turns each frame into an absolute, diffed repaint.
 */
export class FullscreenOutput extends EventEmitter {
  private prev: string[] | null = null;
  readonly isTTY = true;
  constructor(private real: NodeJS.WriteStream, private sink: Sink = (s) => { real.write(s); }) {
    super();
    real.on('resize', this.onResize);
  }
  get columns(): number { return this.real.columns || 80; }
  get rows(): number { return this.real.rows || 24; }
  private onResize = () => {
    // The terminal may have reflowed (or, on a Mac, shifted) the old picture: forget it and repaint all of it.
    this.prev = null;
    this.emit('resize');
  };
  /** Forget what is on screen; the next frame is painted in full (after a resize, or Ctrl+L). */
  invalidate(): void { this.prev = null; }
  write(chunk: string | Uint8Array, enc?: unknown, cb?: unknown): boolean {
    const s = typeof chunk === 'string' ? chunk : Buffer.from(chunk).toString('utf8');
    const done = typeof enc === 'function' ? enc : typeof cb === 'function' ? cb : undefined;
    const rest = s.replace(INK_ERASE, '');
    // A bare erase (Ink's log.clear) or a lone control sequence (Ink hiding or showing the cursor) carries
    // no picture: painting it as a frame would blank the screen for one frame. The cursor stays hidden.
    if (rest && !CONTROL_ONLY.test(rest)) {
      const next = frameRows(s, this.rows);
      const paint = diffFrame(this.prev, next, this.columns, this.rows);
      this.prev = next;
      if (paint) this.sink(SYNC_BEGIN + CURSOR_HIDE + paint + SYNC_END);
    }
    if (done) (done as () => void)();
    return true;
  }
  end(): void { /* the real terminal stays open */ }
  dispose(): void { this.real.off('resize', this.onResize); }
}

let entered: { alt: boolean; mouse: boolean } | null = null;

/** Switch the terminal into the TUI: alternate screen (fullscreen), hidden cursor, mouse wheel, bracketed paste. */
export function enterScreen(opts: { alt: boolean; mouse: boolean; title?: string }): void {
  entered = { alt: opts.alt, mouse: opts.alt && opts.mouse };
  let s = '';
  if (opts.alt) s += ALT_ON + '\x1b[H\x1b[2J' + CURSOR_HIDE;
  if (entered.mouse) setMouse(true, (m) => { s += m; });
  if (opts.title !== undefined) s += `\x1b]0;${opts.title}\x07`;
  s += PASTE_ON;
  process.stdout.write(s);
}

/** The escape string that undoes enterScreen. */
export function leaveSequence(st: { alt: boolean; mouse: boolean }): string {
  // Mouse off whenever the alternate screen was on: /mouse may have turned reporting on after start.
  return PASTE_OFF + (st.mouse || st.alt ? MOUSE_OFF : '') + '\x1b[0m' + CURSOR_SHOW + (st.alt ? ALT_OFF : '') + '\x1b]0;\x07';
}

/**
 * Put the terminal back the way it was. Idempotent, safe from any exit path (quit, crash, SIGINT, SIGTERM,
 * SIGHUP): written straight to fd 1, not process.stdout (which SIGHUP mutes), ignoring a terminal that is gone.
 */
export function leaveScreen(): void {
  if (!entered) return;
  const st = entered;
  entered = null;
  try { writeSync(1, leaveSequence(st)); } catch { /* terminal gone */ }
}

export function screenEntered(): boolean { return entered !== null; }
