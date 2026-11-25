import React from 'react';
import { Box, Text } from 'ink';
import stringWidth from 'string-width';
import { C } from './theme.js';

export interface DashSession {
  id: string;
  title: string;
  sub: string;
  age: string;
}

/** Rows that are not session rows: header, blank, group line, "+ N more", blank, box (3), blank, footer. */
const CHROME = 10;
/** Each session takes three rows: a gap, its title and its folder line. The gap above the selected one is its card's top edge. */
const ROW = 3;
const FIRST = 4;

/** How many sessions fit between the group line and the dispatch box. */
export function dashWindow(height: number): number {
  return Math.max(1, Math.floor((height - CHROME) / ROW));
}

/** 1-based row → new-agent, a visible session, the dispatch box, or nothing. */
export function dashHit(y: number, height: number, shown: number): 'new' | 'input' | number | null {
  if (y <= 1) return 'new';
  if (y >= height - 4) return 'input';
  const i = Math.floor((y - FIRST) / ROW);
  // The gap row above a session is not part of it.
  if (y - FIRST - i * ROW === 0) return null;
  return i >= 0 && i < shown ? i : null;
}

/** Cut to `w` display cells, with an ellipsis when cut. */
function fit(s: string, w: number): string {
  if (w <= 1) return '';
  if (stringWidth(s) <= w) return s;
  let out = '';
  for (const ch of s) { if (stringWidth(out + ch) > w - 1) break; out += ch; }
  return out + '…';
}

const CARD = C.bgHighlight;

/** Full-screen agent list. The list scrolls; the header and the box stay put. */
export function DashboardScreen({ width, height, sessions, index, from, branch, cwd, model, mode, draft, cursor, commands }: {
  width: number;
  height: number;
  sessions: DashSession[];
  index: number;
  from: number;
  branch: string;
  cwd: string;
  model: string;
  mode: string;
  draft: string;
  cursor: number;
  commands: { name: string; desc: string }[];
}): React.ReactElement {
  const room = dashWindow(height);
  const shown = sessions.slice(from, from + room);
  const more = sessions.length - from - shown.length;
  const inner = width - 4;
  const label = `▾ Saved ${sessions.length} `;
  const loc = ` ${cwd}${branch ? ` · ${branch}` : ''} `;
  const status = ` ${model} · ${mode} `;
  const boxW = width - 4;
  const top = '╭' + '─'.repeat(Math.max(0, boxW - 2 - stringWidth(loc))) + loc + '╮';
  const bottom = '╰' + '─'.repeat(Math.max(0, boxW - 2 - stringWidth(status))) + status + '╯';
  const bar = (on: boolean) => <Text color={C.fgDark} backgroundColor={on ? CARD : undefined} bold>{on ? '▏' : ' '}</Text>;
  const before = draft.slice(0, cursor);
  const at = draft.slice(cursor, cursor + 1) || ' ';
  const after = draft.slice(cursor + 1);
  const rows: React.ReactElement[] = [];
  shown.forEach((s, i) => {
    const on = index === from + i + 1;
    const prevOn = i > 0 && index === from + i;
    // The gap row: the selected card's top edge (lower half block, so it sits on any terminal background), or the bottom edge of the card above, or blank.
    rows.push(on
      ? <Text key={`g${s.id}`} color={CARD}>{'▄'.repeat(inner)}</Text>
      : prevOn ? <Text key={`g${s.id}`} color={CARD}>{'▀'.repeat(inner)}</Text> : <Text key={`g${s.id}`}> </Text>);
    const ageW = stringWidth(s.age);
    const title = fit(s.title, inner - 4 - ageW - 2);
    const pad = Math.max(1, inner - 4 - stringWidth(title) - ageW);
    rows.push(
      <Text key={`t${s.id}`} wrap="truncate-end">
        {bar(on)}<Text backgroundColor={on ? CARD : undefined}>{' '}<Text color={C.comment}>◇</Text>{' '}<Text color={C.fg} bold={on}>{title}</Text>{' '.repeat(pad)}<Text color={C.dark5}>{s.age}</Text></Text>
      </Text>,
    );
    const sub = fit(s.sub, inner - 4);
    rows.push(
      <Text key={`s${s.id}`} wrap="truncate-end">
        {bar(on)}<Text backgroundColor={on ? CARD : undefined} color={on ? C.fgDark : C.dark3}>{'   ' + sub + ' '.repeat(Math.max(0, inner - 4 - stringWidth(sub)))}</Text>
      </Text>,
    );
  });
  // The card's bottom edge when the selected session is the last one shown.
  const lastOn = shown.length > 0 && index === from + shown.length;
  return (
    <Box flexDirection="column" width={width} height={height} paddingX={2}>
      <Box height={1} flexShrink={0}>
        <Text color={index === 0 ? C.teal : C.fgDark} bold={index === 0}>+ New Agent</Text>
        <Box flexGrow={1} />
        <Text color={C.dark5}>Open Previous</Text><Text color={C.dark3}> /resume</Text>
      </Box>
      <Text> </Text>
      <Text wrap="truncate-end"><Text color={C.fgDark} bold>{label}</Text><Text color={C.gutter}>{'─'.repeat(Math.max(0, inner - stringWidth(label)))}</Text></Text>
      <Box flexDirection="column" flexShrink={0}>{rows}</Box>
      <Text color={lastOn ? CARD : C.dark5}>{lastOn ? '▀'.repeat(inner) : more > 0 ? `  + ${more} more` : ' '}</Text>
      <Box flexGrow={1} flexShrink={1} />
      {commands.length ? (
        <Box flexDirection="column" flexShrink={0}>
          {commands.slice(0, 6).map((c) => (
            <Text key={c.name} wrap="truncate-end"><Text color={C.yellow}>{c.name.padEnd(16)}</Text><Text color={C.comment}>{c.desc}</Text></Text>
          ))}
        </Box>
      ) : null}
      <Box flexDirection="column" flexShrink={0}>
        <Text color={C.gutter} wrap="truncate-end">{top}</Text>
        <Text wrap="truncate-end">
          <Text color={C.gutter}>│ </Text><Text color={C.teal}>❯ </Text>
          {draft
            ? <Text color={C.fg}>{before}<Text inverse>{at}</Text>{after}</Text>
            : <Text><Text inverse> </Text><Text color={C.dark3}>Dispatch a new agent</Text></Text>}
          <Text>{' '.repeat(Math.max(0, boxW - 5 - (draft ? stringWidth(draft) + (cursor >= draft.length ? 1 : 0) : 21)))}</Text>
          <Text color={C.gutter}>│</Text>
        </Text>
        <Text color={C.gutter} wrap="truncate-end">{bottom}</Text>
      </Box>
      <Text> </Text>
      <Text color={C.dark3} wrap="truncate-end">Enter:open  │  Tab:input  │  Esc:close  │  ?:shortcuts</Text>
    </Box>
  );
}
