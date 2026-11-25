/**
 * Mouse and extended keys (r20). The TUI turns on SGR mouse reporting in the alternate screen, and the stdin
 * wrapper (paste.ts) runs every typed chunk through TermEventParser before Ink sees it:
 *
 *   - SGR mouse reports, ESC [ < b ; x ; y (M|m), become mouse events (click, release, wheel). They never reach
 *     Ink, so "[<64;10;5M" never shows up as typed text.
 *   - A few chords Ink cannot read (Ctrl+. and Ctrl+[ / Ctrl+] / Ctrl+\ in the CSI-u and xterm modifyOtherKeys
 *     forms some terminals send) become key events.
 *
 * Pastes are never parsed: a pasted "\x1b[<0;1;1M" is text. Text selection works while the app owns the
 * mouse. Dragging in the chat selects text and copies it on release (select.ts). Shift while dragging (Option in iTerm2, Fn in Apple Terminal) gives the terminal's own selection, or turn mouse capture off with /mouse.
 */
import { EventEmitter } from 'node:events';

/** Button press (1000), button-drag motion (1002, selects chat text), and SGR coordinates (1006). */
export const MOUSE_ON = '\x1b[?1000h\x1b[?1002h\x1b[?1006h';
/** Every mode a mouse-aware program may have left on, off again (1003 any-motion, 1002 drag, 1000 press, 1006 SGR, 1015 urxvt). */
export const MOUSE_OFF = '\x1b[?1003l\x1b[?1002l\x1b[?1000l\x1b[?1015l\x1b[?1006l';

export interface MouseEvent {
  type: 'mouse';
  /** press / release of a button, or a wheel notch (wheel has no release). */
  kind: 'press' | 'release' | 'wheel' | 'drag';
  /** 0 left, 1 middle, 2 right; for wheel: 'up' | 'down' in `wheel`. */
  button: number;
  wheel?: 'up' | 'down';
  /** 1-based terminal column and row. */
  x: number;
  y: number;
  shift: boolean;
  meta: boolean;
  ctrl: boolean;
}
export interface ChordEvent { type: 'key'; name: 'ctrl+.' | 'ctrl+[' | 'ctrl+]' | 'ctrl+\\' }
export type TermEvent = MouseEvent | ChordEvent;

const SGR = /\x1b\[<(\d+);(\d+);(\d+)([Mm])/g;
/** The same report after the ESC was already consumed as a key. It must not become typed text. */
const BARE = /\[<(\d+);(\d+);(\d+)([Mm])/g;
/** CSI-u (kitty / tmux extended-keys csi-u) and xterm modifyOtherKeys forms of Ctrl+punctuation. */
const CHORDS: [RegExp, ChordEvent['name']][] = [
  [/\x1b\[46;5u|\x1b\[27;5;46~/g, 'ctrl+.'],
  [/\x1b\[91;5u|\x1b\[27;5;91~/g, 'ctrl+['],
  [/\x1b\[93;5u|\x1b\[27;5;93~/g, 'ctrl+]'],
  [/\x1b\[92;5u|\x1b\[27;5;92~/g, 'ctrl+\\'],
];
/** How long the rest of a given-up report may take to arrive. */
const LATE_MS = 1000;
/** An SGR report cut off at the end of a read: ESC, ESC [, ESC [ <, then digits and semicolons. */
const PARTIAL = /\x1b(?:\[(?:<[\d;]*)?)?$/;

export function decodeMouse(b: number, x: number, y: number, final: 'M' | 'm'): MouseEvent {
  const shift = !!(b & 4), meta = !!(b & 8), ctrl = !!(b & 16);
  const base = b & ~(4 | 8 | 16);
  if (base >= 64 && base < 128) return { type: 'mouse', kind: 'wheel', button: base & 3, wheel: (base & 1) ? 'down' : 'up', x, y, shift, meta, ctrl };
  const drag = !!(base & 32);
  return { type: 'mouse', kind: drag ? 'drag' : final === 'm' ? 'release' : 'press', button: base & 3, x, y, shift, meta, ctrl };
}

/** Take mouse reports and extended chords out of a stream of typed input. Keeps a cut-off report for the next read. */
export class TermEventParser {
  private hold = '';
  /** A cut-off report given up on by flush, and when: its rest may still arrive late (a busy event loop). */
  private lost = '';
  private lostAt = 0;
  feed(data: string, now = Date.now()): { text: string; events: TermEvent[] } {
    let s = this.hold + data; this.hold = '';
    // The rest of a report flush gave up on: join them again, so "<65;97;60M" is a wheel notch, never text.
    if (this.lost && now - this.lostAt < LATE_MS && (this.lost === '\x1b[' ? /^</ : /^[\d;]*[Mm]|^[\d;]+$/).test(s)) s = this.lost + s;
    this.lost = '';
    const found: { at: number; ev: TermEvent }[] = [];
    const takeMouse = (_m: string, b: string, x: string, y: string, f: 'M' | 'm') => { found.push({ at: found.length, ev: decodeMouse(Number(b), Number(x), Number(y), f) }); return '\0MOUSE\0'; };
    s = s.replace(SGR, takeMouse);
    s = s.replace(BARE, takeMouse);
    for (const [re, name] of CHORDS) s = s.replace(re, () => { found.push({ at: found.length, ev: { type: 'key', name } }); return '\0MOUSE\0'; });
    s = s.split('\0MOUSE\0').join('');
    // A read can end inside a mouse report, even right after its ESC or ESC [. Hold the tail: if the rest of a report
    // follows it is a mouse event, else (flush) a lone ESC or ESC [ is a key. Never type "<0;12;5M" as text.
    const tail = PARTIAL.exec(s);
    if (tail) { this.hold = tail[0]; s = s.slice(0, tail.index); }
    return { text: s, events: found.map((f) => f.ev) };
  }
  /**
   * Nothing followed the held tail in time: a lone ESC is the Esc key. ESC [ and an unfinished report are dropped
   * (ESC [ alone is a cut mouse report far more often than Alt+[), but kept a while in case the rest comes late.
   */
  flush(now = Date.now()): string {
    const h = this.hold; this.hold = '';
    if (h === '\x1b') return h;
    this.lost = h; this.lostAt = now;
    return '';
  }
  get holding(): boolean { return this.hold.length > 0; }
  /** The held tail is a lone ESC, which may be the Esc key, so it should be let go quickly. */
  get holdingKey(): boolean { return this.hold === '\x1b'; }
}

/** Mouse and chord events from the TUI's stdin, for the app to subscribe to. */
export const termEvents = new EventEmitter();
termEvents.setMaxListeners(20);

/** Whether the app turned mouse reporting on, so /mouse can toggle it and cleanup knows to turn it off. */
let mouseOn = false;
export function mouseActive(): boolean { return mouseOn; }
export function setMouse(on: boolean, write: (s: string) => void = (s) => { process.stdout.write(s); }): void {
  mouseOn = on;
  try { write(on ? MOUSE_ON : MOUSE_OFF); } catch { /* terminal gone */ }
}
