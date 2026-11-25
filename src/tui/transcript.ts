/**
 * The transcript as pure data → lines. Consecutive tool calls fold into one dim line with a diamond
 * ("Ran 6 commands"), thoughts into "Thought for 2.3s", subagents into "Subagent completed in 12m39s: …".
 * Every foldable block has a stable id; the caller owns a `ReadonlySet<string>` of expanded ids and
 * flips it with `toggleBlock`. `render` returns the lines plus each block's line span, so a click or
 * Enter on a row maps back to a block with `blockAtLine`. Finished blocks are memoized, so streaming
 * only re-renders the live tail.
 */
import stringWidth from 'string-width';
import { C, R } from './theme.js';
import { cellSafe, diffLines, inline, markdown, spinner, wrap, type Entry, type Line, type Seg } from './lines.js';

export type ToolEntry = Extract<Entry, { kind: 'tool' }>;
type Kind<K extends Entry['kind']> = Extract<Entry, { kind: K }>;

const W = (s: string) => stringWidth(s);
const lineW = (l: Line) => l.reduce((a, s) => a + W(s.t), 0);
export const DIAMOND = '◆';

// ───────────────────────────── formatting ─────────────────────────────

/** "2.3s", "52s", "12m39s", "2h3m". */
export function fmtDuration(ms: number): string {
  const s = Math.max(0, ms) / 1000;
  if (s < 10) return `${(Math.floor(s * 10) / 10).toFixed(1)}s`;
  if (s < 60) return `${Math.floor(s)}s`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m}m${Math.floor(s % 60)}s`;
  return `${Math.floor(m / 60)}h${m % 60}m`;
}

/** Local wall-clock time like "1:27 PM". */
export function fmtClock(at: number): string {
  const d = new Date(at);
  const h = d.getHours();
  return `${h % 12 || 12}:${String(d.getMinutes()).padStart(2, '0')} ${h < 12 ? 'AM' : 'PM'}`;
}

/** 140123 → "140K", 1_200_000 → "1.2M". */
export function fmtTokens(n: number): string {
  if (n < 1000) return String(Math.round(n));
  if (n < 1_000_000) return `${Math.round(n / 1000)}K`;
  return `${(n / 1_000_000).toFixed(1).replace(/\.0$/, '')}M`;
}

/** Left segments, right segments, padded to exactly `w` cells (left is cut when they collide). */
export function spread(left: Seg[], right: Seg[], w: number): Line {
  const rw = lineW(right);
  const room = Math.max(0, w - rw - (rw ? 1 : 0));
  const out: Seg[] = [];
  let used = 0;
  for (const s of left) {
    if (used >= room) break;
    let t = cellSafe(s.t);
    if (used + W(t) > room) {
      let cut = '';
      for (const ch of t) { if (W(cut + ch) > room - used - 1) break; cut += ch; }
      t = cut + '…';
    }
    out.push({ ...s, t });
    used += W(t);
  }
  const pad = Math.max(rw ? 1 : 0, w - used - rw);
  return [...out, { t: ' '.repeat(pad) }, ...right];
}

// ───────────────────────────── tool facts ─────────────────────────────

export type ToolCat = 'command' | 'read' | 'edit' | 'search' | 'web' | 'subagent' | 'agent' | 'todo' | 'other';
export interface ToolFacts { cat: ToolCat; name: string; command?: string; description?: string; path?: string; pattern?: string; model?: string }

function argsOf(e: ToolEntry): Record<string, unknown> {
  const raw = e.rawInput;
  if (raw && typeof raw === 'object' && !Array.isArray(raw)) return raw as Record<string, unknown>;
  for (const s of [e.input, e.title]) {
    if (typeof s === 'string' && s.trim().startsWith('{')) {
      try { const v = JSON.parse(s); if (v && typeof v === 'object') return v; } catch { /* not JSON */ }
    }
  }
  return {};
}

const str = (v: unknown) => (typeof v === 'string' && v.trim() ? v.trim() : undefined);
const oneLine = (s: string) => s.replace(/\s+/g, ' ').trim();

export function isSubagentTool(e: Entry): boolean {
  return e.kind === 'tool' && /^subagent(\b|_)/i.test(e.title);
}

/** What a tool call did, from its name and arguments; never the raw JSON. */
export function toolFacts(e: ToolEntry): ToolFacts {
  const a = argsOf(e);
  const name = e.title.trim().startsWith('{') ? (e.toolKind || 'tool') : e.title.trim();
  const low = name.toLowerCase();
  const path = str(a.file_path) ?? str(a.path) ?? str(a.filePath);
  if (/^subagent(\b|_)/.test(low)) return { cat: 'subagent', name, description: str(a.description) ?? str(a.title), model: str(a.model) };
  if (/^(bash|shell|sh|pwsh|powershell|exec|run_command|terminal(_\w+)?)$/.test(low) || (str(a.command) && !path)) {
    return { cat: 'command', name, command: str(a.command) ?? str(a.cmd), description: str(a.description) };
  }
  if (/^(read|read_file|view|cat)$/.test(low)) return { cat: 'read', name, path };
  if (/^(write|edit|multi_edit|str_replace_editor|apply_patch|create|patch)$/.test(low)) {
    if (low === 'str_replace_editor' && a.command === 'view') return { cat: 'read', name, path };
    return { cat: 'edit', name, path };
  }
  if (/^(grep|glob|search|find|ls|list)$/.test(low)) return { cat: 'search', name, pattern: str(a.pattern) ?? str(a.query) ?? str(a.glob), path };
  if (/^web_(search|fetch)$/.test(low)) return { cat: 'web', name, pattern: str(a.query) ?? str(a.url) };
  if (/^todo/.test(low)) return { cat: 'todo', name };
  if (/^(job_\w+|list_agents|send_message|wait(_\w+)?|kill_\w+|agent_\w+)$/.test(low)) return { cat: 'agent', name };
  const m = /^(Read|Edit|Write|Create)\s+(.+)$/.exec(name);
  if (m) return { cat: m[1] === 'Read' ? 'read' : 'edit', name, path: m[2] };
  return { cat: 'other', name, path, pattern: str(a.pattern) ?? str(a.query) };
}

const running = (e: ToolEntry) => e.status === 'pending' || e.status === 'in_progress';
const failed = (e: ToolEntry) => e.status === 'failed';

function shortPath(p: string, cwd?: string): string {
  if (cwd && p.startsWith(cwd + '/')) return p.slice(cwd.length + 1);
  return p;
}

function lowerFirst(s: string): string { return s ? s[0].toLowerCase() + s.slice(1) : s; }

/** A description that already starts with a run verb ("Run seq 1 to 40") must not read "Ran run seq…". */
function ranLabel(d: string): string { return `Ran ${lowerFirst(d.replace(/^(?:run|runs|running|ran|execute|executes|executing)\s+/i, ''))}`; }

/** One-call label: "Ran tests", "Read src/a.ts", "Searched for foo". */
function singleLabel(f: ToolFacts, cwd?: string): string {
  switch (f.cat) {
    case 'command': return f.description ? ranLabel(oneLine(f.description)) : `Ran ${oneLine(f.command ?? f.name)}`;
    case 'read': return `Read ${f.path ? shortPath(f.path, cwd) : 'a file'}`;
    case 'edit': return `Edited ${f.path ? shortPath(f.path, cwd) : 'a file'}`;
    case 'search': return f.pattern ? `Searched for ${oneLine(f.pattern)}` : `Listed ${f.path ? shortPath(f.path, cwd) : 'files'}`;
    case 'web': return f.name === 'web_fetch' ? `Fetched ${f.pattern ?? 'a page'}` : `Searched the web for ${f.pattern ?? '…'}`;
    case 'todo': return 'Updated the plan';
    case 'agent': return f.name === 'send_message' ? 'Messaged a subagent' : f.name === 'list_agents' ? 'Listed subagents' : /^job_output$/.test(f.name) ? 'Checked a background job' : `Checked ${f.name.replace(/_/g, ' ')}`;
    default: return `Called ${f.name}${f.path ? ` ${shortPath(f.path, cwd)}` : f.pattern ? ` ${oneLine(f.pattern)}` : ''}`;
  }
}

const PLURAL: Record<ToolCat, [string, string, string]> = {
  command: ['Ran', 'command', 'commands'],
  read: ['Read', 'file', 'files'],
  edit: ['Edited', 'file', 'files'],
  search: ['Searched', 'time', 'times'],
  web: ['Fetched', 'page', 'pages'],
  todo: ['Updated', 'plan', 'plans'],
  subagent: ['Started', 'subagent', 'subagents'],
  agent: ['Checked', 'background job', 'background jobs'],
  other: ['Called', 'tool', 'tools'],
};

/** "Ran 3 commands, read 2 files" for a run of tool calls. */
export function groupSummary(tools: readonly ToolEntry[], cwd?: string): string {
  if (tools.length === 1) return singleLabel(toolFacts(tools[0]), cwd);
  const counts = new Map<ToolCat, number>();
  for (const t of tools) { const c = toolFacts(t).cat; counts.set(c, (counts.get(c) ?? 0) + 1); }
  return [...counts].map(([cat, n], i) => {
    const [verb, one, many] = PLURAL[cat];
    const v = i === 0 ? verb : lowerFirst(verb);
    return cat === 'todo' ? (i === 0 ? 'Updated the plan' : 'updated the plan') : `${v} ${n} ${n === 1 ? one : many}`;
  }).join(', ');
}

// ───────────────────────────── blocks ─────────────────────────────

export type Block =
  | { type: 'tools'; id: string; entries: ToolEntry[] }
  | { type: 'subagent'; id: string; entries: [ToolEntry] }
  | { type: 'thought'; id: string; entries: [Kind<'thought'>] }
  | { type: 'user'; id: string; entries: [Kind<'user'>] }
  | { type: 'assistant'; id: string; entries: [Kind<'assistant'>] }
  | { type: 'other'; id: string; entries: [Entry] };

/** Fold entries into blocks with stable ids (entries only ever get appended). */
export function groupEntries(entries: readonly Entry[]): Block[] {
  const out: Block[] = [];
  entries.forEach((e, i) => {
    if (e.kind === 'tool' && !isSubagentTool(e)) {
      const prev = out[out.length - 1];
      if (prev?.type === 'tools' && !!prev.entries[0].stale === !!e.stale) prev.entries.push(e);
      else out.push({ type: 'tools', id: `tools:${e.id}`, entries: [e] });
    } else if (e.kind === 'tool') out.push({ type: 'subagent', id: `sub:${e.id}`, entries: [e] });
    else if (e.kind === 'thought') {
      // A thought between two tool calls of one run does not split the "Ran N commands" group: the group keeps
      // going and the thought folds into it (one group per run of commands). A trailing thought, still streaming or
      // followed by a reply, stays its own block.
      const prev = out[out.length - 1];
      let j = i + 1;
      while (j < entries.length && entries[j].kind === 'thought') j++;
      const nx = entries[j];
      if (prev?.type === 'tools' && nx?.kind === 'tool' && !isSubagentTool(nx) && !!nx.stale === !!prev.entries[0].stale) return;
      out.push({ type: 'thought', id: `thought:${i}`, entries: [e] });
    }
    else if (e.kind === 'user') out.push({ type: 'user', id: `user:${i}`, entries: [e] });
    else if (e.kind === 'assistant') out.push({ type: 'assistant', id: `msg:${i}`, entries: [e] });
    else out.push({ type: 'other', id: `${e.kind}:${i}`, entries: [e] });
  });
  return out;
}

export function toggleBlock(expanded: ReadonlySet<string>, id: string): ReadonlySet<string> {
  const next = new Set(expanded);
  if (next.has(id)) next.delete(id); else next.add(id);
  return next;
}

export interface Span { id: string; start: number; end: number; toggle: boolean }

/** The block whose lines include `line` (0-based index into `render().lines`). */
export function blockAtLine(spans: readonly Span[], line: number): Span | undefined {
  let lo = 0, hi = spans.length - 1;
  while (lo <= hi) {
    const mid = (lo + hi) >> 1;
    const s = spans[mid];
    if (line < s.start) hi = mid - 1;
    else if (line >= s.end) lo = mid + 1;
    else return s;
  }
  return undefined;
}

/** The last foldable block (what Enter toggles when nothing is selected). */
export function lastToggleable(spans: readonly Span[]): Span | undefined {
  for (let i = spans.length - 1; i >= 0; i--) if (spans[i].toggle) return spans[i];
  return undefined;
}

// ───────────────────────────── block rendering ─────────────────────────────

export interface RenderOpts {
  width: number;
  tick: number;
  now: number;
  expanded: ReadonlySet<string>;
  /** Ctrl+E: open thought blocks only. Tool groups stay folded (Enter, o, click). */
  expandAll?: boolean;
  cwd?: string;
  /** Model a subagent uses when its call names none. */
  subagentModel?: string;
}

const dim = (t: string): Seg => ({ t, c: C.comment });

function diamondHead(label: Seg[], w: number, live: boolean, tick: number, glyph?: Seg): Line[] {
  const g: Seg = glyph ?? (live ? { t: spinner(tick), c: R.running } : { t: DIAMOND, c: C.green });
  return wrap(label, w, [g, { t: ' ' }], [{ t: '  ' }]);
}

function preview(text: string, w: number, max: number): Line[] {
  const rows = cellSafe(text).replace(/\s+$/, '').split('\n');
  if (!rows.length || (rows.length === 1 && !rows[0].trim())) return [];
  const shown = rows.slice(0, max);
  const out: Line[] = [];
  shown.forEach((r, i) => {
    const first: Seg[] = [{ t: i === 0 ? '    ⎿ ' : '      ', c: C.gutter }];
    let t = r;
    if (W(t) > w - 6) { let cut = ''; for (const ch of t) { if (W(cut + ch) > w - 7) break; cut += ch; } t = cut + '…'; }
    out.push([...first, { t, c: C.dark5 }]);
  });
  if (rows.length > max) out.push([{ t: '      ' }, dim(`… ${rows.length - max} more line${rows.length - max === 1 ? '' : 's'}`)]);
  return out;
}

/** One call under an open group. With full set (the group is open), the output is all of it; a folded group shows its header only. */
function toolDetail(e: ToolEntry, w: number, tick: number, cwd?: string, full = false): Line[] {
  const f = toolFacts(e);
  const glyph: Seg = running(e) ? { t: spinner(tick), c: R.running } : failed(e) ? { t: '✗', c: R.fail } : { t: '•', c: C.gutter };
  const head: Seg[] = f.cat === 'command'
    ? [{ t: '$ ', c: C.comment }, { t: oneLine(f.command ?? f.name), c: C.fg }]
    : [{ t: singleLabel(f, cwd), c: C.fgDark }];
  const out = wrap(head, w, [{ t: '  ' }, glyph, { t: ' ' }], [{ t: '      ' }]);
  if (e.diff) out.push(...diffLines(e.diff, w, 12).map((l) => [{ t: '  ' }, ...l]));
  else if (f.cat !== 'read' || failed(e)) out.push(...preview(e.output, w, full ? Infinity : failed(e) ? 6 : 4));
  return out;
}

function renderTools(b: Extract<Block, { type: 'tools' }>, o: RenderOpts, open: boolean): Line[] {
  const live = b.entries.some(running);
  const nFail = b.entries.filter(failed).length;
  const label: Seg[] = [{ t: groupSummary(b.entries, o.cwd), c: C.comment }];
  if (live) {
    const cur = [...b.entries].reverse().find(running)!;
    if (b.entries.length > 1) label.push(dim(' · '), { t: `running ${singleLabel(toolFacts(cur), o.cwd).replace(/^Ran /, '')}`, c: C.dark5 });
  }
  if (nFail) label.push(dim(' · '), { t: `${nFail} failed`, c: R.fail });
  const out = diamondHead(label, o.width, live, o.tick);
  if (open) for (const e of b.entries) out.push(...toolDetail(e, o.width, o.tick, o.cwd, true));
  return out;
}

const SETTLED = /^Background subagent\s+(\S+)\s+(finished|was stopped|failed|ran out of room|declined|stopped)/i;

/** Child id named in a subagent call's output ("subagentId": "…" or a bare id). */
export function subagentIdOf(e: ToolEntry): string | undefined {
  const m = /"?subagent_?id"?\s*[:=]\s*"?([\w-]+)/i.exec(e.output) ?? /\b([0-9a-f]{8}-[0-9a-f-]{8,}|sa_[\w-]+)\b/i.exec(e.output);
  return m?.[1];
}

/**
 * A "Background subagent <id> finished…" message settles the matching subagent call.
 * Returns the new entries, or undefined when the text is not such a message.
 */
export function settleSubagent(entries: readonly Entry[], text: string, at: number): Entry[] | undefined {
  const m = SETTLED.exec(text.trim());
  if (!m) return undefined;
  const ok = /finished/i.test(m[2]);
  let idx = -1;
  for (let i = entries.length - 1; i >= 0; i--) {
    const e = entries[i];
    if (e.kind === 'tool' && isSubagentTool(e) && e.subEnd === undefined && (subagentIdOf(e) === m[1] || e.output.includes(m[1]))) { idx = i; break; }
  }
  if (idx < 0) for (let i = entries.length - 1; i >= 0; i--) { const e = entries[i]; if (e.kind === 'tool' && isSubagentTool(e) && e.subEnd === undefined) { idx = i; break; } }
  if (idx < 0) return [...entries];
  const e = entries[idx] as ToolEntry;
  const body = text.trim().split('\n').slice(1).join('\n').trim();
  const next = [...entries];
  next[idx] = { ...e, subEnd: at, subOk: ok, subText: body || undefined };
  return next;
}

/**
 * Settle subagent rows from the session log's notices, matched by child id only.
 * Returns the same array when nothing changed (keeps memoized blocks).
 */
export function applySettles(entries: Entry[], settles: readonly { childId: string; ok: boolean; at: number; text?: string }[]): Entry[] {
  let next: Entry[] | undefined;
  for (const st of settles) {
    const list = next ?? entries;
    const idx = list.findIndex((e) => e.kind === 'tool' && isSubagentTool(e) && e.subEnd === undefined && (subagentIdOf(e) === st.childId || e.output.includes(st.childId)));
    if (idx < 0) continue;
    next ??= [...entries];
    const e = next[idx] as ToolEntry;
    next[idx] = { ...e, subEnd: st.at, subOk: st.ok, subText: st.text || e.subText };
  }
  return next ?? entries;
}

/** True while a background subagent has not settled (its tool call returns at once). */
export function subagentRunning(e: ToolEntry): boolean {
  if (e.subEnd !== undefined || failed(e)) return false;
  return running(e) || !!subagentIdOf(e);
}

function renderSubagent(b: Extract<Block, { type: 'subagent' }>, o: RenderOpts, open: boolean): Line[] {
  const e = b.entries[0];
  const f = toolFacts(e);
  const title = `"${oneLine(f.description ?? 'subagent')}"`;
  const model = f.model ?? (e.subLabel ? e.subLabel.replace(/^same model as you/, o.subagentModel ?? 'same model') : o.subagentModel);
  const start = e.at ?? o.now;
  const live = subagentRunning(e);
  let label: Seg[];
  if (live) label = [dim('Subagent running: '), { t: title, c: C.fgDark }, dim(` · Working${model ? ` (${model})` : ''}`), dim(` · ${fmtDuration(o.now - start)}`)];
  else if (failed(e) || e.subOk === false) label = [{ t: `Subagent failed${e.subEnd ? ` after ${fmtDuration(e.subEnd - start)}` : ''}: `, c: R.fail }, { t: title, c: C.fgDark }, ...(!open && failed(e) && e.output ? [dim(` · ${oneLine(e.output).slice(0, 120)}`)] : [])];
  else label = [dim(`Subagent completed${e.subEnd ? ` in ${fmtDuration(e.subEnd - start)}` : ''}: `), { t: title, c: C.fgDark }];
  const out = diamondHead(label, o.width, live, o.tick, failed(e) || e.subOk === false ? { t: DIAMOND, c: R.fail } : undefined);
  if (open) {
    const prompt = str(argsOf(e).prompt);
    if (prompt) out.push(...preview(prompt, o.width, 4));
    if (e.subText) out.push(...preview(e.subText, o.width, 6));
    else if (failed(e)) out.push(...preview(e.output, o.width, 4));
  }
  return out;
}

function renderThought(b: Extract<Block, { type: 'thought' }>, o: RenderOpts, open: boolean): Line[] {
  const e = b.entries[0];
  const label = e.open && !e.text.trim() ? 'Thinking…' : e.ms !== undefined ? `Thought for ${fmtDuration(e.ms)}` : 'Thought';
  const out = diamondHead([dim(label)], o.width, false, o.tick);
  if (open && e.text.trim()) {
    for (const para of e.text.trim().split('\n')) out.push(...wrap([{ t: para, c: R.thinking, i: true }], o.width, [{ t: '  ' }]));
  }
  return out;
}

function renderUser(b: Extract<Block, { type: 'user' }>, o: RenderOpts, open: boolean): Line[] {
  const e = b.entries[0];
  const w = o.width;
  const ts = e.at ? fmtClock(e.at) : '';
  const bg = C.bgHighlight;
  // Each line of the message is wrapped on its own: a raw newline inside a row would leave the block and the
  // chat area (the terminal moves to the next row mid-frame). Tabs become spaces for the same reason.
  const tw = Math.max(10, w - 4 - (ts ? W(ts) + 2 : 0));
  const body: Line[] = [];
  e.text.trim().replace(/\r\n?/g, '\n').replace(/\t/g, '  ').split('\n').forEach((line, i) => {
    body.push(...wrap(line ? [{ t: line, c: C.fg, bg }] : [], tw, i === 0 ? [{ t: '❯ ', c: C.cyan, bg, b: true }] : [{ t: '  ', bg }], [{ t: '  ', bg }]));
  });
  const max = open ? body.length : 4;
  const rows = body.slice(0, max);
  if (body.length > max) rows[max - 1] = [...rows[max - 1], { t: ' …', c: C.comment, bg }];
  const out: Line[] = [[{ t: ' '.repeat(w), bg }]];
  rows.forEach((r, i) => {
    const right: Seg[] = i === 0 && ts ? [{ t: ts, c: C.comment, bg }, { t: ' ', bg }] : [];
    const l = spread([{ t: ' ', bg }, ...r], right, w);
    out.push(l.map((s) => ({ ...s, bg })));
  });
  out.push([{ t: ' '.repeat(w), bg }]);
  return out;
}

function renderAssistant(b: Extract<Block, { type: 'assistant' }>, o: RenderOpts): Line[] {
  const e = b.entries[0];
  const ts = e.at ? fmtClock(e.at) : '';
  const tw = ts ? W(ts) + 2 : 0;
  const base: Partial<Seg> = e.stale ? { c: C.comment, d: true } : {};
  const lines = markdown(e.text.trim() || '…', Math.max(10, o.width - tw), [], [], base);
  if (ts && lines.length) lines[0] = spread(lines[0], [dim(ts)], o.width);
  return lines;
}

function renderOther(b: Extract<Block, { type: 'other' }>, o: RenderOpts, lineOf: OtherRenderer): Line[] {
  const e = b.entries[0];
  if (e.kind === 'status') return wrap([dim(e.text)], o.width);
  return lineOf(e, o.width, o.tick).filter((l, i) => !(i === 0 && l.length === 0));
}

export type OtherRenderer = (e: Entry, w: number, tick: number) => Line[];

/** Is the block still changing (streaming, running)? Live blocks are never memoized. */
function isLive(b: Block): boolean {
  switch (b.type) {
    case 'tools': return b.entries.some(running);
    case 'subagent': return subagentRunning(b.entries[0]);
    case 'thought': case 'assistant': return b.entries[0].open;
    case 'other': return b.entries[0].kind === 'plan';
    default: return false;
  }
}

const toggleable = (b: Block) => b.type === 'tools' || b.type === 'subagent' || b.type === 'thought' || (b.type === 'user' && (b.entries[0].text.length > 200 || b.entries[0].text.trim().split('\n').length > 4));
const isRow = (b: Block) => b.type === 'tools' || b.type === 'subagent' || b.type === 'thought';

export interface Rendered { lines: Line[]; spans: Span[]; blocks: number; reused: number }

/**
 * A renderer with a memo of finished blocks. Keep one per transcript (e.g. in a ref) and call
 * `render` every frame: unchanged finished blocks reuse their lines.
 */
export function createTranscriptRenderer(other: OtherRenderer) {
  let memo = new Map<string, { refs: readonly Entry[]; key: string; lines: Line[] }>();
  return function render(entries: readonly Entry[], o: RenderOpts): Rendered {
    const blocks = groupEntries(entries);
    const next = new Map<string, { refs: readonly Entry[]; key: string; lines: Line[] }>();
    const lines: Line[] = [];
    const spans: Span[] = [];
    let reused = 0;
    let prevRow = false;
    for (const b of blocks) {
      const open = o.expanded.has(b.id) || (!!o.expandAll && b.type === 'thought');
      const key = `${o.width}|${open ? 1 : 0}|${o.cwd ?? ''}|${o.subagentModel ?? ''}`;
      let body: Line[];
      const hit = memo.get(b.id);
      if (hit && hit.key === key && hit.refs.length === b.entries.length && hit.refs.every((r, i) => r === b.entries[i]) && !isLive(b)) {
        body = hit.lines; reused++;
      } else {
        switch (b.type) {
          case 'tools': body = renderTools(b, o, open); break;
          case 'subagent': body = renderSubagent(b, o, open); break;
          case 'thought': body = renderThought(b, o, open); break;
          case 'user': body = renderUser(b, o, open); break;
          case 'assistant': body = renderAssistant(b, o); break;
          default: body = renderOther(b, o, other);
        }
      }
      if (!isLive(b)) next.set(b.id, { refs: [...b.entries], key, lines: body });
      const row = isRow(b);
      if (lines.length && !(row && prevRow)) lines.push([]);
      spans.push({ id: b.id, start: lines.length, end: lines.length + body.length, toggle: toggleable(b) });
      for (const l of body) lines.push(l);
      prevRow = row;
    }
    memo = next;
    return { lines, spans, blocks: blocks.length, reused };
  };
}

// ───────────────────────────── chrome ─────────────────────────────

/** Header: BS badge, session title, branch + cwd, "used / max" context and [Dashboard]. */
export function headerLine(o: { title?: string; branch?: string; cwd: string; used?: number; size?: number; width: number }): Line {
  const left: Seg[] = [{ t: ' BS ', c: C.bg, bg: C.green, b: true }, { t: ' ' }];
  if (o.title) left.push({ t: oneLine(o.title), c: C.fg, b: true }, { t: '  ' });
  if (o.branch) left.push({ t: `⎇ ${o.branch}`, c: C.magenta }, { t: ' ' });
  left.push(dim(o.cwd));
  const right: Seg[] = [];
  if (o.size) right.push(dim('ctx '), { t: `${fmtTokens(o.used ?? 0)} / ${fmtTokens(o.size)}`, c: C.fgDark }, dim(' │ '));
  right.push({ t: '[Dashboard]', c: C.comment });
  return spread(left, right, o.width);
}

/** The running-task line above the input: "↳ Running tests… 12s" · "2m11s ↓140K [stop]". */
export function taskLine(o: { label: string; labelMs: number; turnMs: number; tokens?: number; width: number; tick: number }): Line {
  const left: Seg[] = [{ t: '↳ ', c: C.comment }, { t: spinner(o.tick) + ' ', c: R.running }, { t: oneLine(o.label), c: C.fgDark }, dim(` ${fmtDuration(o.labelMs)}`)];
  const right: Seg[] = [dim(fmtDuration(o.turnMs))];
  if (o.tokens) right.push(dim(` ↓${fmtTokens(o.tokens).toLowerCase()}`));
  right.push({ t: ' ' }, { t: '[stop]', c: C.red });
  return spread(left, right, o.width);
}

/** What the agent is doing right now, for `taskLine`. */
export function currentActivity(entries: readonly Entry[], now: number, cwd?: string): { label: string; since: number } | undefined {
  for (let i = entries.length - 1; i >= 0; i--) {
    const e = entries[i];
    if (e.kind === 'user') break;
    if (e.kind === 'tool' && running(e)) {
      const f = toolFacts(e);
      const label = f.cat === 'command' ? (f.description ? oneLine(f.description) : `$ ${oneLine(f.command ?? f.name)}`) : singleLabel(f, cwd);
      return { label, since: e.at ?? now };
    }
    if (e.kind === 'thought' && e.open) return { label: 'Thinking', since: e.at ?? now };
    if (e.kind === 'assistant' && e.open) return { label: 'Writing', since: e.at ?? now };
    if (e.kind === 'tool' || e.kind === 'thought' || e.kind === 'assistant') return { label: 'Thinking', since: e.kind === 'tool' ? (e.endAt ?? e.at ?? now) : (e.at ?? now) };
  }
  return undefined;
}

export interface SubagentRow { id: string; title: string; model?: string; since: number }

export function runningSubagents(entries: readonly Entry[], defaultModel?: string): SubagentRow[] {
  const out: SubagentRow[] = [];
  for (const e of entries) {
    if (e.kind !== 'tool' || !isSubagentTool(e) || !subagentRunning(e)) continue;
    const f = toolFacts(e);
    out.push({ id: e.id, title: oneLine(f.description ?? 'subagent'), model: f.model ?? defaultModel, since: e.at ?? Date.now() });
  }
  return out;
}

/** Collapsible "Subagents" section: "▾ Subagents 2" then one row per running subagent. */
export function subagentSection(subs: readonly SubagentRow[], open: boolean, width: number, now: number, tick: number): Line[] {
  if (!subs.length) return [];
  const out: Line[] = [[{ t: open ? '▾ ' : '▸ ', c: C.comment }, { t: 'Subagents', c: C.fgDark, b: true }, dim(` ${subs.length}`)]];
  if (!open) return out;
  for (const s of subs) {
    out.push(spread(
      [dim('  :: '), { t: spinner(tick) + ' ', c: R.running }, dim('Subagent '), { t: s.title, c: C.fgDark }, dim(' · Working')],
      [...(s.model ? [{ t: s.model, c: R.model }] : []), dim(` ${fmtDuration(now - s.since)}`)],
      width,
    ));
  }
  return out;
}

/** Footer: shortcut hints on the left, "model (effort) · mode" on the right. */
export function footerLine(o: { hints: [string, string][]; model?: string; provider?: string; effort?: string; extra?: string[]; mode?: string; modeColor?: string; state?: Seg[]; width: number }): Line {
  const left: Seg[] = [];
  o.hints.forEach(([k, d], i) => {
    if (i) left.push({ t: ' │ ', c: C.gutter });
    left.push({ t: k, c: C.fgDark }, dim(`:${d}`));
  });
  // Without a model the right side is the state only (the prompt box's border carries the model and mode).
  if (o.model === undefined || o.mode === undefined) return spread(left, o.state ?? [], o.width);
  const right: Seg[] = [...(o.state?.length ? [...o.state, dim(' · ')] : [])];
  if (o.provider) right.push({ t: o.provider, c: C.fgDark }, dim(' · '));
  right.push({ t: o.model, c: R.model });
  if (o.effort) right.push(dim(` · ${o.effort}`));
  for (const x of o.extra ?? []) right.push(dim(` · ${x}`));
  right.push(dim(' · '), { t: o.mode, c: o.modeColor ?? C.fgDark });
  return spread(left, right, o.width);
}

/** The model, its effort and the mode, as the prompt box's bottom border shows them: "deepseek-v4.1-flash (high) · auto". */
export function statusSegs(o: { model: string; provider?: string; effort?: string; extra?: string[]; mode: string; modeColor?: string }): Seg[] {
  const out: Seg[] = [];
  if (o.provider) out.push(dim(`${o.provider} · `));
  out.push({ t: o.model, c: R.model });
  if (o.effort) out.push(dim(` (${o.effort})`));
  for (const x of o.extra ?? []) out.push(dim(` · ${x}`));
  out.push(dim(' · '), { t: o.mode, c: o.modeColor ?? C.fgDark });
  return out;
}

/**
 * The prompt box, drawn by hand so the status sits in its bottom border:
 * ╭──────╮ / │ ❯ text │ / ╰── model (effort) · mode ─╯. `lines` are the prompt rows, each at most width - 4 cells.
 */
export function promptBox(lines: Line[], width: number, border: string, status: Seg[]): Line[] {
  const b = (t: string): Seg => ({ t, c: border });
  const inner = width - 4;
  const rows: Line[] = [[b('╭' + '─'.repeat(width - 2) + '╮')]];
  for (const l of lines) rows.push([b('│ '), ...l, { t: ' '.repeat(Math.max(0, inner - lineW(l))) }, b(' │')]);
  let st = status;
  // A status wider than the border keeps its right end (the mode) and drops the left.
  while (st.length > 1 && lineW(st) > width - 6) st = st.slice(1);
  const sw = lineW(st);
  rows.push(sw > width - 6 ? [b('╰' + '─'.repeat(width - 2) + '╯')] : [b('╰' + '─'.repeat(width - 5 - sw) + ' '), ...st, b(' ─╯')]);
  return rows;
}

/**
 * A `tool_call` notification → entries. A call id already on screen is updated in place, never appended again
 * (a re-sent or replayed call used to leave a second, never-finished spinner row showing the raw arguments), and
 * an update never moves a finished call back to running.
 */
export function applyToolCall(entries: readonly Entry[], call: ToolEntry): Entry[] {
  let at = -1;
  for (let i = entries.length - 1; i >= 0; i--) { const e = entries[i]; if (e.kind === 'tool' && e.id === call.id && !e.stale) { at = i; break; } }
  if (at < 0) return [...entries, call];
  const old = entries[at] as ToolEntry;
  // A row first seen in the session log (no time stamp, status "completed") takes the live status and start time.
  const done = !running(old) && old.at !== undefined;
  const merged: ToolEntry = { ...old, at: old.at ?? call.at, title: call.title || old.title, toolKind: call.toolKind ?? old.toolKind,
    rawInput: call.rawInput ?? old.rawInput, output: done ? old.output : call.output || old.output, status: done ? old.status : call.status };
  return entries.map((e, i) => (i === at ? merged : e));
}

/**
 * The turn ended (done, stopped or failed): a tool call the harness never finished cannot still be running, so it
 * stops spinning and reads as interrupted. Background subagents keep running past the turn and are left alone.
 */
export function settleRunningTools(entries: readonly Entry[], now: number): Entry[] {
  let changed = false;
  const out = entries.map((e) => {
    if (e.kind !== 'tool' || !running(e) || isSubagentTool(e)) return e;
    changed = true;
    return { ...e, status: 'failed', output: e.output || 'interrupted', endAt: now };
  });
  return changed ? out : (entries as Entry[]);
}

// ───────────────────────────── session-log sync ─────────────────────────────

export interface LogMessage { id: string; role: 'user' | 'assistant' | 'tool'; text: string; toolName?: string; callId?: string }

/**
 * Log rows from the session file → entries. A tool call and its result become ONE finished tool entry
 * (arguments parsed, never shown as JSON). Rows for calls already on screen (same call id) are dropped,
 * which is what used to duplicate every command with a spinner and raw JSON.
 */
/**
 * The session log can hold a reply before (or while) its chunks stream in. The log copy has no time stamp; the
 * streamed one does. Since the last prompt, drop a log copy that a streamed reply repeats (or, while it still
 * streams, starts) so one reply is one row.
 */
export function dropLogEchoes(es: Entry[]): Entry[] {
  let u = -1;
  for (let i = es.length - 1; i >= 0; i--) if (es[i].kind === 'user') { u = i; break; }
  const live: { text: string; open: boolean }[] = [];
  for (let i = u + 1; i < es.length; i++) {
    const e = es[i];
    if (e.kind === 'assistant' && e.at !== undefined && e.text.trim()) live.push({ text: e.text.trim(), open: e.open });
  }
  if (!live.length) return es;
  const echo = (e: Entry, i: number) => i > u && e.kind === 'assistant' && e.at === undefined
    && live.some((s) => e.text.trim() === s.text || (s.open && e.text.trim().startsWith(s.text)));
  const out = es.filter((e, i) => !echo(e, i));
  return out.length === es.length ? es : out;
}

export function entriesFromLog(log: readonly LogMessage[], shown: readonly Entry[]): Entry[] {
  const known = new Set<string>();
  for (const e of shown) if (e.kind === 'tool') known.add(e.id);
  const out: Entry[] = [];
  const byCall = new Map<string, number>();
  for (const m of log) {
    if (m.role !== 'tool') {
      if (m.role === 'user') {
        const settled = settleSubagent(out, m.text, Date.now());
        if (settled) { out.splice(0, out.length, ...settled); continue; }
        out.push({ kind: 'user', text: m.text });
      } else out.push({ kind: 'assistant', text: m.text, open: false });
      continue;
    }
    const id = m.callId ?? m.id;
    if (known.has(id)) continue;
    if (m.toolName === 'result') {
      const at = byCall.get(id);
      if (at !== undefined) { const e = out[at] as ToolEntry; out[at] = { ...e, output: m.text }; }
      else { byCall.set(id, out.length); out.push({ kind: 'tool', id, title: 'tool', status: 'completed', output: m.text }); }
      continue;
    }
    let rawInput: unknown;
    try { rawInput = m.text.trim() ? JSON.parse(m.text) : undefined; } catch { rawInput = undefined; }
    const at = byCall.get(id);
    if (at !== undefined) { const e = out[at] as ToolEntry; out[at] = { ...e, title: m.toolName ?? e.title, rawInput: rawInput ?? e.rawInput }; continue; }
    byCall.set(id, out.length);
    out.push({ kind: 'tool', id, title: m.toolName ?? 'tool', status: 'completed', output: '', rawInput });
  }
  return out;
}
