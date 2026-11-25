/**
 * Mouse text selection in the chat. A press in the chat body anchors a range, a drag moves its head, and the
 * release copies the text under the range. Rows are transcript lines (not screen rows), so a selection stays on
 * its text when the chat scrolls. Columns count code points of a line's plain text.
 */
import { C } from './theme.js';
import type { Line } from './lines.js';

/** A point in the transcript: [line index, column]. */
export type Pt = [number, number];

/** Put a range in reading order: start at or before end. */
export function normalizeSel(anchor: Pt, head: Pt): { a: Pt; b: Pt } {
  const before = anchor[0] < head[0] || (anchor[0] === head[0] && anchor[1] <= head[1]);
  return before ? { a: anchor, b: head } : { a: head, b: anchor };
}

/** The cells [c0, c1) of a line with the selection colours. Segments keep their own style; only the split changes. */
export function markCols(line: Line, c0: number, c1: number): Line {
  const out: Line = [];
  let pos = 0;
  for (const s of line) {
    const chars = [...s.t];
    let i = 0;
    while (i < chars.length) {
      const on = pos + i >= c0 && pos + i < c1;
      let j = i + 1;
      while (j < chars.length && (pos + j >= c0 && pos + j < c1) === on) j++;
      out.push(on ? { ...s, t: chars.slice(i, j).join(''), c: C.bg, bg: C.teal } : { ...s, t: chars.slice(i, j).join('') });
      i = j;
    }
    pos += chars.length;
  }
  return out;
}

/** The text a range covers, one line per transcript row, trailing spaces dropped. */
export function selectedText(lines: Line[], a: Pt, b: Pt): string {
  const out: string[] = [];
  for (let n = a[0]; n <= b[0] && n < lines.length; n++) {
    const chars = [...lines[n].map((s) => s.t).join('')];
    const c0 = n === a[0] ? a[1] : 0;
    const c1 = n === b[0] ? b[1] : chars.length;
    out.push(chars.slice(c0, c1).join('').replace(/\s+$/, ''));
  }
  return out.join('\n');
}
