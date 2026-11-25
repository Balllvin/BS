import React from 'react';
import { Box, Text } from 'ink';
import { C } from './theme.js';

export interface Cmd { name: string; desc: string }

/** Slash commands matching what was typed: the exact name first, then names that start with it, then letters in order. */
export function commandMatches(commands: Cmd[], q: string): Cmd[] {
  if (!q.startsWith('/') || q.includes(' ')) return [];
  const hit = (name: string) => {
    if (name.startsWith(q)) return true;
    let i = 0;
    for (const ch of name) { if (ch === q[i]) i++; if (i === q.length) return true; }
    return false;
  };
  return commands.filter((c, i, all) => hit(c.name) && all.findIndex((x) => x.name === c.name) === i)
    .sort((a, b) => Number(b.name === q) - Number(a.name === q) || Number(b.name.startsWith(q)) - Number(a.name.startsWith(q)));
}

/** `/model` and `/model flint` search models. `/mode` does not. */
export function modelSearchQuery(input: string): string | null {
  if (input === '/model') return '';
  if (input.startsWith('/model ')) return input.slice('/model '.length);
  return null;
}

const SLOT = 8;

/** Only the rows that exist. A closed menu takes no space, so the chat sits against the prompt. */
export function MenuSlot({ rows, width }: { rows: string[]; width: number }): React.ReactElement | null {
  const shown = rows.slice(0, SLOT);
  if (!shown.length) return null;
  return (
    <Box flexDirection="column" width={width} height={shown.length} flexShrink={0} overflow="hidden">
      {shown.map((row, i) => <Text key={`r${i}`} wrap="truncate-end">{row}</Text>)}
    </Box>
  );
}
