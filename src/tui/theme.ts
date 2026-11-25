/**
 * "bsnight" palette. Colors and role assignments are ported from the dark theme of the
 * upstream terminal UI this TUI's look is based on (Apache-2.0); see CREDITS.md and NOTICE.
 */
export const C = {
  bg: '#0a0a0a',
  bgMain: '#141414',
  bgHighlight: '#242424',
  fg: '#e1e1e1',
  fgDark: '#c8c8c8',
  gutter: '#414141',
  comment: '#6c6c6c',
  dark3: '#5a5a5a',
  dark5: '#787878',
  blue: '#7aa2f7',
  blue1: '#3A95AB',
  cyan: '#7dcfff',
  green: '#9ece6a',
  magenta: '#bb9af7',
  orange: '#ff9e64',
  purple: '#9d7cd8',
  red: '#f7768e',
  teal: '#1abc9c',
  yellow: '#e0af68',
  plan: '#FFDB8D',
  promptBorder: '#323237',
  promptBorderActive: '#505058',
  diffDelBg: '#420e14',
  diffInsBg: '#063806',
  link: '#7aa6da',
  codeBg: '#1c1c1c',
} as const;

/** Semantic roles. */
export const R = {
  user: C.fgDark,
  userGlyph: C.comment,
  assistant: C.fg,
  assistantGlyph: C.magenta,
  thinking: C.dark5,
  running: C.magenta,
  ok: C.green,
  fail: C.red,
  path: C.orange,
  command: C.yellow,
  model: C.teal,
  heading: C.teal,
  code: C.cyan,
  border: C.gutter,
  dim: C.comment,
  notice: C.yellow,
  error: C.red,
};

export const MODE_COLOR: Record<string, string> = {
  plan: C.plan,
  ask: C.blue,
  auto: C.green,
  'always-approve': C.red,
  'dont-ask': C.yellow,
};
