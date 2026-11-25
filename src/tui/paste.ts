/**
 * B41 (v0.2.14): bracketed paste. The TUI turns on the terminal's bracketed-paste mode (ESC[?2004h), and this
 * stdin wrapper sits between the terminal and Ink. Everything between ESC[200~ and ESC[201~ is one paste, of any
 * length and across any number of reads; the markers never reach Ink, so '[200~' never shows up as typed text.
 * While Ink handles a chunk that was a paste, currentPaste() returns its raw text: a paste is always text and
 * never answers a dialog, not even a one-character "y" or a pasted "a" + Enter.
 */
import { EventEmitter } from 'node:events';
import { TermEventParser, termEvents, type TermEvent } from './mouse.js';

export const PASTE_ON = '\x1b[?2004h';
export const PASTE_OFF = '\x1b[?2004l';
const START = '\x1b[200~';
const END = '\x1b[201~';
/** A paste whose end marker never arrives (a broken terminal) is closed after this long so typing is not swallowed. */
const PASTE_TIMEOUT_MS = 2000;

interface Item { text: string; paste: boolean }
let active: string | null = null;
/** The raw text of the paste Ink is handling right now, or null for typed keys. */
export function currentPaste(): string | null { return active; }

/** Split one stream of terminal input into typed chunks and pastes. Keeps state between calls. */
export class PasteParser {
  private inPaste = false;
  private buf = '';
  private hold = '';
  feed(data: string): Item[] {
    const out: Item[] = [];
    let s = this.hold + data; this.hold = '';
    while (s) {
      if (!this.inPaste) {
        const i = s.indexOf(START);
        if (i < 0) {
          // A stray end marker (typed by hand, or a paste that started before we did) is dropped too.
          let t = s.split(END).join('');
          // Keep a partial start marker at the end of a read for the next one (never a lone Esc: that is a key).
          const tail = partialTail(t, START) || partialTail(t, END);
          if (tail) { this.hold = t.slice(t.length - tail); t = t.slice(0, t.length - tail); }
          if (t) out.push({ text: t, paste: false });
          break;
        }
        const before = s.slice(0, i).split(END).join('');
        if (before) out.push({ text: before, paste: false });
        this.inPaste = true; this.buf = ''; s = s.slice(i + START.length);
      } else {
        const j = s.indexOf(END);
        if (j < 0) {
          const tail = partialTail(s, END);
          this.buf += s.slice(0, s.length - tail); this.hold = tail ? s.slice(s.length - tail) : '';
          break;
        }
        this.buf += s.slice(0, j);
        // A nested start marker inside a paste is not part of the text.
        const text = this.buf.split(START).join('');
        if (text) out.push({ text, paste: true });
        this.inPaste = false; this.buf = ''; s = s.slice(j + END.length);
      }
    }
    return out;
  }
  get pasting(): boolean { return this.inPaste; }
  /** Close an unterminated paste (timeout): whatever arrived is still a paste. */
  flush(): Item[] {
    const text = (this.buf + this.hold).split(START).join('').split(END).join('');
    const wasPaste = this.inPaste;
    this.inPaste = false; this.buf = ''; this.hold = '';
    return text ? [{ text, paste: wasPaste }] : [];
  }
}

/** Length of the longest suffix of s that is a proper prefix of marker, at least 3 chars ("\x1b[2"). */
function partialTail(s: string, marker: string): number {
  for (let n = Math.min(marker.length - 1, s.length); n >= 3; n--) if (s.endsWith(marker.slice(0, n))) return n;
  return 0;
}

/**
 * One key per piece. Ink reads each chunk as a single keypress, so keys that arrive together (fast typing, or a
 * busy render while a reply streams) would be typed as text: Backspace became an invisible \x7f and arrows "[D".
 * Printable runs stay together, with one Enter right after them ("text\r" is a typed line, which a dialog
 * queues as a message and never takes as an answer); every other escape sequence and control key is its own key.
 */
const KEY = /\x1b?\x1b\[[0-9;:?<>=]*[ -/]*[@-~]|\x1bO[\s\S]|\x1b[\s\S]?|\r\n|[\x00-\x1a\x1c-\x1f\x7f]|[^\x00-\x1f\x7f]+\r?/g;
export function splitKeys(s: string): string[] {
  return s.match(KEY) ?? [];
}

/** Wrap the real stdin for Ink: same TTY surface (raw mode, ref/unref, readable/read), pastes taken apart. */
export function pasteStdin(real: NodeJS.ReadStream): NodeJS.ReadStream {
  const em = new EventEmitter() as EventEmitter & Record<string, unknown>;
  const parser = new PasteParser();
  const queue: Item[] = [];
  let timer: NodeJS.Timeout | undefined;
  let listening = false;
  const term = new TermEventParser();
  let termTimer: NodeJS.Timeout | undefined;
  let termGen = 0;
  // r20: mouse reports and extended chords come out of typed chunks (never pastes) before Ink sees them.
  const push = (raw: Item[]) => {
    const items: Item[] = [];
    const events: TermEvent[] = [];
    for (const it of raw) {
      if (it.paste) { items.push(it); continue; }
      const r = term.feed(it.text);
      events.push(...r.events);
      for (const k of splitKeys(r.text)) items.push({ text: k, paste: false });
    }
    if (termTimer) { clearTimeout(termTimer); termTimer = undefined; }
    const gen = ++termGen;
    // A held Esc that nothing follows was a key after all: deliver it shortly. After a busy stretch (a big render)
    // the timer and the rest of the report are both due; timers run before input is read, so wait one turn
    // (setImmediate runs after the read) and flush only if no input came in between.
    if (term.holding) {
      termTimer = setTimeout(() => {
        termTimer = undefined;
        setImmediate(() => {
          if (gen !== termGen || !term.holding) return;
          const t = term.flush();
          if (t) { queue.push({ text: t, paste: false }); em.emit('readable'); }
        });
      }, term.holdingKey ? 15 : 100);
      termTimer.unref();
    }
    for (const ev of events) termEvents.emit('event', ev);
    if (!items.length) return;
    queue.push(...items); em.emit('readable');
  };
  const onData = (d: Buffer | string) => {
    push(parser.feed(typeof d === 'string' ? d : d.toString('utf8')));
    if (timer) { clearTimeout(timer); timer = undefined; }
    if (parser.pasting) { timer = setTimeout(() => { timer = undefined; push(parser.flush()); }, PASTE_TIMEOUT_MS); timer.unref(); }
  };
  const listen = (on: boolean) => {
    if (on === listening) return;
    listening = on;
    if (on) real.on('data', onData); else { real.removeListener('data', onData); real.pause(); }
  };
  Object.assign(em, {
    isTTY: real.isTTY,
    setRawMode: (m: boolean) => { real.setRawMode?.(m); return em; },
    setEncoding: () => em,
    ref: () => { real.ref(); return em; },
    unref: () => { real.unref(); return em; },
    pause: () => { real.pause(); return em; },
    resume: () => { real.resume(); return em; },
    read: () => {
      const it = queue.shift();
      if (!it) { active = null; return null; }
      active = it.paste ? it.text : null;
      return it.text;
    },
  });
  em.on('newListener', (ev: string) => { if (ev === 'readable') listen(true); });
  em.on('removeListener', (ev: string) => { if (ev === 'readable' && em.listenerCount('readable') === 0) { listen(false); active = null; } });
  return em as unknown as NodeJS.ReadStream;
}
