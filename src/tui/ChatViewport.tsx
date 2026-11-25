/**
 * ChatViewport (v0.2.24): the fixed-height, internally scrolling chat area. It takes rows that are already
 * wrapped to its width (one Line per terminal row, so heights are exact) and the scroll state, and draws the
 * visible window, a scrollbar in the last column, and a "new messages" hint while scrolled up.
 */
import React from 'react';
import { Box, Text } from 'ink';
import { C } from './theme.js';
import { cellSafe, type Entry, type Line } from './lines.js';
import type { Rendered, RenderOpts, Span } from './transcript.js';
import { thumbOf, windowOf, type ScrollState } from './viewport.js';
import { markCols, type Pt } from './select.js';

function Row({ line }: { line: Line }) {
  if (!line.length) return <Text> </Text>;
  return (
    <Text wrap="truncate-end">
      {line.map((s, i) => (
        <Text key={i} color={s.c} backgroundColor={s.bg} bold={s.b} dimColor={s.d} italic={s.i} underline={s.u}>{cellSafe(s.t).replace(/\n/g, " ")}</Text>
      ))}
    </Text>
  );
}

/** The hint row shown at the bottom of the viewport while it is scrolled up. */
export function scrollHint(s: ScrollState): Line | null {
  if (s.fromBottom <= 0) return null;
  if (s.unseen > 0) return [{ t: ' ↓ new messages ', c: C.bg, bg: C.teal, b: true }, { t: `  ${s.fromBottom} lines below · End or wheel down to follow`, c: C.dark5 }];
  return [{ t: ` ↓ ${s.fromBottom} more lines below `, c: C.fgDark, bg: C.bgHighlight }, { t: '  End jumps to the latest', c: C.dark3 }];
}

/** The prompt pinned at the top of the chat: its rows in `lines` are [start, start + rows.length). */
export interface Pin { id: string; start: number; rows: Line[] }

/**
 * Keep the prompt being answered pinned at the top of the chat while its reply scrolls under it: the last
 * message that starts above the window, at most a third of the chat tall (its folded head). Null when the
 * message is on screen whole, or the chat is too short to give rows away.
 */
export function pinnedPrompt(lines: Line[], spans: readonly Span[], start: number, height: number): Pin | null {
  if (height < 9 || start <= 0) return null;
  let sp: Span | undefined;
  for (const s of spans) { if (s.start >= start) break; if (s.id.startsWith('user:')) sp = s; }
  if (!sp) return null;
  const body = lines.slice(sp.start, sp.end);
  const max = Math.min(6, Math.floor(height / 3));
  // Over the cap: the top rows, then the block's bottom pad row so it still reads as one block.
  const rows = body.length <= max ? body : [...body.slice(0, max - 1), body[body.length - 1]];
  return { id: sp.id, start: sp.start, rows };
}

/**
 * `mark`: the selected block's rows [start, end) in `lines`; they get a bar in the left gutter (the chat has
 * keyboard focus and ↑↓ / a click selected that block).
 */
export function ChatViewport({ lines, state, width, height, mark, sel, pin }: { lines: Line[]; state: ScrollState; width: number; height: number; mark?: { start: number; end: number } | null; sel?: { a: Pt; b: Pt } | null; pin?: Pin | null }) {
  const { start, end } = windowOf(state, height);
  const gutter = (l: Line, i: number): Line => {
    const on = !!mark && start + i >= mark.start && start + i < mark.end && l.some((s) => s.t.trim());
    return [{ t: on ? '▎' : ' ', c: C.teal }, ...l];
  };
  // A mouse selection: the first and last rows are cut at their columns, rows between are whole.
  const cut = (l: Line, n: number): Line => {
    if (!sel || n < sel.a[0] || n > sel.b[0]) return l;
    return markCols(l, n === sel.a[0] ? sel.a[1] : 0, n === sel.b[0] ? sel.b[1] : Infinity);
  };
  const rows = lines.slice(start, end).map((l, i) => gutter(cut(l, start + i), i));
  // The pinned prompt covers the top rows (they come back into view once the prompt itself is scrolled to).
  if (pin) pin.rows.forEach((l, i) => { if (i < rows.length) rows[i] = [{ t: ' ' }, ...cut(l, pin.start + i)]; });
  // The chat starts at the top and grows down toward the prompt box.
  const pad = Math.max(0, height - rows.length);
  const hint = scrollHint(state);
  if (hint && rows.length >= height) rows[rows.length - 1] = [{ t: ' ' }, ...hint];
  const thumb = thumbOf(state, height);
  const bodyW = Math.max(1, width - (thumb ? 2 : 0));
  return (
    <Box flexDirection="row" height={height} width={width} overflow="hidden">
      <Box flexDirection="column" width={bodyW} height={height} overflow="hidden">
        {rows.map((l, i) => <Row key={i} line={l} />)}
        {pad ? Array.from({ length: pad }, (_, i) => <Text key={`p${i}`}> </Text>) : null}
      </Box>
      {thumb ? (
        <Box flexDirection="column" width={1} height={height} marginLeft={1}>
          {Array.from({ length: height }, (_, i) => (
            <Text key={i} color={i >= thumb[0] && i < thumb[0] + thumb[1] ? C.dark5 : C.gutter}>{i >= thumb[0] && i < thumb[0] + thumb[1] ? '┃' : '│'}</Text>
          ))}
        </Box>
      ) : null}
    </Box>
  );
}

/**
 * The chat as rows for the viewport, one per terminal row: the grouped blocks of transcript.ts (tool groups,
 * thoughts, subagents, messages) plus each block's row span, so a click or Enter can find the block under a row.
 * `render` is one createTranscriptRenderer() per transcript; it memoizes finished blocks by entry identity, so a
 * token or a spinner tick re-wraps only the live tail, never the history above it.
 */
export function transcriptRows(entries: readonly Entry[], o: RenderOpts, render: (entries: readonly Entry[], o: RenderOpts) => Rendered): Rendered {
  return render(entries, o);
}
