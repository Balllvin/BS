import stringWidth from 'string-width';
import { C, R } from './theme.js';
import { summary, type DiffView } from '../diff.js';

export interface Seg { t: string; c?: string; bg?: string; b?: boolean; d?: boolean; i?: boolean; u?: boolean }
export type Line = Seg[];

/** `stale` marks output from a turn attempt that failed and was retried on a fallback model. */
export type Entry = ({ stale?: boolean }) & (
  | { kind: 'user'; text: string; at?: number }
  | { kind: 'assistant'; text: string; open: boolean; mid?: string; at?: number }
  /** `ms`: how long the model reasoned before this thought arrived (shown as "Thought for 2.3s"). */
  | { kind: 'thought'; text: string; open: boolean; mid?: string; at?: number; ms?: number }
  /**
   * `rawInput`: the tool arguments as the harness sent them (never shown as JSON). `at`/`endAt`: start and
   * finish times. Subagent calls return at once and settle later: `subEnd`/`subOk`/`subText` record that.
   */
  | { kind: 'tool'; id: string; title: string; toolKind?: string; status: string; output: string; input?: string; diff?: DiffView;
      rawInput?: unknown; at?: number; endAt?: number; subEnd?: number; subOk?: boolean; subText?: string; subLabel?: string }
  | { kind: 'plan'; items: { content: string; status: string }[] }
  | { kind: 'notice'; text: string; level: 'info' | 'warn' | 'error' }
  /** A dim one-line session status, e.g. "Context 80% full. Compacting…". */
  | { kind: 'status'; text: string; at?: number });

const width = (s: string) => stringWidth(s);

/** Word-wrap styled segments to `w` columns; `indent` segments prefix continuation lines. */
/**
 * Text that occupies exactly the cells the layout measured: no ANSI/OSC escapes or control characters
 * from model or tool output (they move the cursor and push right borders off), tabs as spaces, and no
 * lone UTF-16 surrogates (a string cut through an emoji is written as U+FFFD, the "─�" seen at box edges).
 */
export function cellSafe(t: string): string {
  return t
    .replace(/\x1b\[[0-?]*[ -\/]*[@-~]|\x1b\][^\x07\x1b]*(?:\x07|\x1b\\)|\x1b[@-Z\\-_]/g, '')
    .replace(/\t/g, '    ')
    .replace(/[\x00-\x09\x0b-\x1f\x7f-\x9f]/g, '')
    .replace(/[\ud800-\udbff](?![\udc00-\udfff])|(?<![\ud800-\udbff])[\udc00-\udfff]/g, '');
}

export function wrap(segs: Seg[], w: number, first: Seg[] = [], cont: Seg[] = first.map((s) => ({ ...s, t: ' '.repeat(width(s.t)) }))): Line[] {
  const lines: Line[] = [];
  let cur: Seg[] = [...first];
  let curW = first.reduce((a, s) => a + width(s.t), 0);
  const startW = curW;
  const contW = cont.reduce((a, s) => a + width(s.t), 0);
  const push = () => { lines.push(cur); cur = [...cont]; curW = contW; };
  for (const seg of segs) {
    const tokens = cellSafe(seg.t).split(/(\s+)/).filter((x) => x.length);
    for (let tok of tokens) {
      const isSpace = /^\s+$/.test(tok);
      let tw = width(tok);
      if (curW + tw > w) {
        if (isSpace) { push(); continue; }
        if (curW > (lines.length ? contW : startW)) push();
        while (width(tok) > w - curW) {
          // hard-break very long tokens
          let cut = '';
          for (const ch of tok) { if (width(cut + ch) > w - curW) break; cut += ch; }
          if (!cut) { push(); continue; }
          cur.push({ ...seg, t: cut });
          tok = tok.slice(cut.length);
          push();
        }
        tw = width(tok);
      }
      if (!tok) continue;
      if (isSpace && lines.length && curW === contW && curW > 0) continue; // drop the space a wrap broke on, keep real indentation
      cur.push({ ...seg, t: tok });
      curW += tw;
    }
  }
  lines.push(cur);
  return lines;
}

/** Inline markdown: **bold**, `code`, [links](url). */
export function inline(text: string, base: Partial<Seg> = {}): Seg[] {
  const out: Seg[] = [];
  const re = /(\*\*[^*]+\*\*|`[^`]+`|\[[^\]]+\]\([^)]+\))/g;
  let last = 0;
  for (const m of text.matchAll(re)) {
    if (m.index! > last) out.push({ ...base, t: text.slice(last, m.index) });
    const tok = m[0];
    if (tok.startsWith('**')) out.push({ ...base, t: tok.slice(2, -2), b: true });
    else if (tok.startsWith('`')) out.push({ ...base, t: tok.slice(1, -1), c: R.code });
    else { const mm = /\[([^\]]+)\]\(([^)]+)\)/.exec(tok)!; out.push({ ...base, t: mm[1], c: C.link, u: true }); }
    last = m.index! + tok.length;
  }
  if (last < text.length) out.push({ ...base, t: text.slice(last) });
  return out;
}

/** Light markdown renderer: headings, fences, lists, quotes, inline styles. */
export function markdown(text: string, w: number, first: Seg[], cont: Seg[], base: Partial<Seg> = {}): Line[] {
  const out: Line[] = [];
  let inFence = false;
  let lineIdx = 0;
  for (const raw of text.split('\n')) {
    const pre = lineIdx++ === 0 ? first : cont;
    if (/^\s*```/.test(raw)) {
      inFence = !inFence;
      out.push([...pre, { t: inFence ? '┌ ' + raw.trim().slice(3) : '└', c: C.gutter }]);
      continue;
    }
    if (inFence) {
      const s = raw.replace(/\t/g, '  ');
      out.push(...wrap([{ t: s, c: C.fgDark, bg: C.codeBg }], w, [...pre, { t: '│ ', c: C.gutter }], [...cont, { t: '│ ', c: C.gutter }]));
      continue;
    }
    const h = /^(#{1,6})\s+(.*)$/.exec(raw);
    if (h) { out.push(...wrap([{ t: h[2], c: h[1].length === 1 ? R.heading : C.blue, b: true }], w, pre, cont)); continue; }
    const li = /^(\s*)([-*+]|\d+[.)])\s+(.*)$/.exec(raw);
    if (li) {
      const bullet = /\d/.test(li[2]) ? li[2] + ' ' : '• ';
      const ind = li[1] ?? '';
      out.push(...wrap(inline(li[3], base), w, [...pre, { t: ind + bullet, c: C.dark5 }], [...cont, { t: ind + ' '.repeat(width(bullet)) }]));
      continue;
    }
    if (/^>\s?/.test(raw)) { out.push(...wrap(inline(raw.replace(/^>\s?/, ''), { ...base, i: true, c: C.comment }), w, [...pre, { t: '▎ ', c: C.gutter }], [...cont, { t: '▎ ', c: C.gutter }])); continue; }
    if (/^\s*([-*_])\1{2,}\s*$/.test(raw)) { out.push([...pre, { t: '─'.repeat(Math.max(4, Math.min(40, w - 4))), c: C.gutter }]); continue; }
    out.push(...wrap(inline(raw, base), w, pre, cont));
  }
  return out;
}

const SPIN = ['⠋', '⠙', '⠹', '⠸', '⠼', '⠴', '⠦', '⠧', '⠇', '⠏'];
export function spinner(tick: number): string { return SPIN[tick % SPIN.length]; }

function statusGlyph(status: string, tick: number): Seg {
  switch (status) {
    case 'completed': return { t: '✓', c: R.ok };
    case 'failed': return { t: '✗', c: R.fail };
    case 'pending': return { t: '○', c: C.dark5 };
    default: return { t: spinner(tick), c: R.running };
  }
}

/** `expanded`: the block was opened with a click, → or Enter: every output line, thinking shown. */
export interface EntryOpts { showThinking: boolean; expanded?: boolean }

/** Whether a collapsed block hides anything a click / → would show. */
export function expandable(e: Entry, showThinking: boolean): boolean {
  if (e.kind === 'thought') return !showThinking && !!e.text.trim();
  if (e.kind !== 'tool') return false;
  if (e.diff) return true;
  const n = e.output.replace(/\s+$/, '').split('\n').length;
  return n > (e.status === 'failed' ? 8 : 5) || e.output.split('\n').some((l) => l.length > 80);
}

export function entryLines(e: Entry, w: number, tick: number, opts: EntryOpts): Line[] {
  const lines = freshLines(e, w, tick, opts);
  if (!e.stale) return lines;
  // Superseded attempt: grey it out so the retried answer below doesn't read as a duplicate.
  return lines.map((l) => l.map((s) => ({ t: s.t, c: C.dark3, d: true, i: s.i })));
}

function freshLines(e: Entry, w: number, tick: number, opts: EntryOpts): Line[] {
  const bodyW = Math.max(20, w);
  switch (e.kind) {
    case 'user':
      return [[], ...wrap(inline(e.text, { c: R.user }), bodyW, [{ t: '› ', c: R.userGlyph, b: true }], [{ t: '  ' }]).map((l) => l)];
    case 'assistant':
      return [[], ...markdown(e.text.replace(/^\n+/, ''), bodyW, [{ t: '● ', c: R.assistantGlyph }], [{ t: '  ' }], { c: R.assistant })];
    case 'thought': {
      if (!opts.showThinking && !opts.expanded) {
        const words = e.text.trim().split(/\s+/).length;
        return [[], [{ t: e.open ? spinner(tick) + ' ' : '✻ ', c: R.thinking }, { t: e.open ? 'Thinking…' : `Thought (${words} words)`, c: R.thinking, i: true }, { t: '  ctrl+e to show', c: C.gutter }]];
      }
      return [[], ...wrap([{ t: e.text.trim(), c: R.thinking, i: true }], bodyW, [{ t: '✻ ', c: R.thinking }], [{ t: '  ' }])];
    }
    case 'tool': {
      const lines: Line[] = [[]];
      const title = e.title || e.toolKind || 'tool';
      const m = /^(\w[\w-]*)\s*[:(]?\s*(.*?)\)?$/.exec(title);
      const head: Seg[] = m && m[2]
        ? [{ t: m[1], c: C.fg, b: true }, { t: ' ' }, { t: m[2], c: /\//.test(m[2]) ? R.path : R.command }]
        : [{ t: title, c: C.fg, b: true }];
      lines.push(...wrap(head, bodyW, [statusGlyph(e.status, tick), { t: ' ' }], [{ t: '  ' }]));
      if (e.diff) { lines.push(...diffLines(e.diff, bodyW, opts.expanded ? 100000 : undefined)); return lines; }
      const out = e.output.replace(/\s+$/, '');
      if (out) {
        const outLines = out.split('\n');
        const max = opts.expanded ? Infinity : e.status === 'failed' ? 8 : 5;
        const shown = outLines.slice(0, max);
        shown.forEach((ol, i) => {
          const isDel = /^-(?!--)/.test(ol), isIns = /^\+(?!\+\+)/.test(ol);
          const seg: Seg = { t: opts.expanded ? ol : ol.slice(0, bodyW * 2), c: isDel ? C.red : isIns ? C.green : C.comment, bg: isDel ? C.diffDelBg : isIns ? C.diffInsBg : undefined };
          lines.push(...wrap([seg], bodyW, [{ t: i === 0 ? '  ⎿ ' : '    ', c: C.gutter }], [{ t: '    ' }]).slice(0, opts.expanded ? undefined : 2));
        });
        if (outLines.length > max) lines.push([{ t: `    … ${outLines.length - max} more lines`, c: C.dark3 }, { t: '  click or → to expand', c: C.gutter }]);
      }
      return lines;
    }
    case 'plan': {
      const lines: Line[] = [[], [{ t: '☰ ', c: C.plan }, { t: 'Plan', c: C.plan, b: true }]];
      for (const it of e.items) {
        const g = it.status === 'completed' ? { t: '☒ ', c: R.ok } : it.status === 'in_progress' ? { t: '◐ ', c: R.running } : { t: '☐ ', c: C.dark5 };
        lines.push(...wrap([{ t: it.content, c: it.status === 'completed' ? C.comment : C.fgDark }], bodyW, [{ t: '  ' }, g], [{ t: '    ' }]));
      }
      return lines;
    }
    case 'status':
      return [[], [{ t: e.text, c: C.comment }]];
    case 'notice': {
      const c = e.level === 'error' ? R.error : e.level === 'warn' ? R.notice : C.dark5;
      return [[], ...wrap([{ t: e.text, c }], bodyW, [{ t: e.level === 'error' ? '✗ ' : e.level === 'warn' ? '! ' : '· ', c }], [{ t: '  ' }])];
    }
  }
}

/** Truncate a string to `w` display columns. */
function clip(s: string, w: number): string {
  if (width(s) <= w) return s;
  let out = '';
  for (const ch of s) { if (width(out + ch) > w - 1) break; out += ch; }
  return out + '…';
}

/** Coloured, line-numbered diff block for edit/write tool calls. */
export function diffLines(v: DiffView, w: number, maxLines = 30): Line[] {
  const lines: Line[] = [];
  lines.push(...wrap([{ t: summary(v), c: C.comment }], w, [{ t: '  ⎿ ', c: C.gutter }], [{ t: '    ' }]));
  const all = v.hunks.flatMap((h, i) => (i > 0 ? [null, ...h.lines] : h.lines));
  const numW = Math.max(3, ...all.map((l) => String((l && (l.op === '-' ? l.oldNo : l.newNo)) ?? '').length));
  const textW = Math.max(8, w - 4 - numW - 3);
  for (const l of all.slice(0, maxLines)) {
    if (!l) { lines.push([{ t: '    ' + ' '.repeat(numW) + ' ⋮', c: C.dark3 }]); continue; }
    const no = String((l.op === '-' ? l.oldNo : l.newNo) ?? '').padStart(numW);
    const bg = l.op === '+' ? C.diffInsBg : l.op === '-' ? C.diffDelBg : undefined;
    const fg = l.op === '+' ? C.green : l.op === '-' ? C.red : C.comment;
    const text = clip(l.text.replace(/\t/g, '  '), textW);
    lines.push([
      { t: '    ' },
      { t: no + ' ', c: l.op === ' ' ? C.dark3 : fg, bg },
      { t: l.op + ' ', c: fg, bg, b: l.op !== ' ' },
      { t: bg ? text.padEnd(textW + text.length - width(text)) : text, c: l.op === ' ' ? C.fgDark : fg, bg },
    ]);
  }
  if (all.length > maxLines) lines.push([{ t: `    … ${all.length - maxLines} more diff lines`, c: C.dark3 }]);
  return lines;
}

/** Pack tip phrases into as few lines as fit `w` columns, breaking only between phrases. */
export function flowTips(parts: string[], w: number): string[] {
  const out: string[] = [];
  let cur = '';
  for (const p of parts) {
    const cand = cur ? `${cur} · ${p}` : p;
    if (cur && cand.length > w) { out.push(cur); cur = p; } else cur = cand;
  }
  if (cur) out.push(cur);
  return out;
}

/** B32: append a streamed text chunk. Chunks of the same open message join; a new agent message (another
 *  messageId) starts its own entry instead of being glued onto the previous one. */
export function appendTextChunk(es: Entry[], kind: 'assistant' | 'thought', text: string, mid?: string, time?: { at: number; since?: number }): Entry[] {
  const last = es[es.length - 1];
  if (last && last.kind === kind && last.open && (!mid || !last.mid || last.mid === mid)) return [...es.slice(0, -1), { ...last, text: last.text + text, ...(mid ? { mid } : {}) }];
  const closed = es.map((e) => (e.kind === 'assistant' || e.kind === 'thought') && e.open ? { ...e, open: false } : e);
  const stamp = time ? { at: time.at, ...(kind === 'thought' && time.since !== undefined ? { ms: Math.max(0, time.at - time.since) } : {}) } : {};
  return [...closed, { kind, text, open: true, ...(mid ? { mid } : {}), ...stamp } as Entry];
}
