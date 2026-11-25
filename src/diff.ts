/**
 * File-edit diffs for the transcript. The harness reports edit/write tool calls over ACP with
 * only their raw arguments, so BS snapshots the file when the call starts, reads it again when
 * the call completes, and diffs the two. If the snapshot raced the write (before == after), it
 * falls back to diffing the tool's own old/new strings, located in the file for line numbers.
 */
import { existsSync, readFileSync, statSync } from 'node:fs';
import { isAbsolute, resolve, relative } from 'node:path';

export type DiffOp = { op: ' ' | '-' | '+'; text: string; oldNo?: number; newNo?: number };
export interface Hunk { lines: DiffOp[] }
export interface DiffView { path: string; added: number; removed: number; hunks: Hunk[]; created: boolean; /** a write that left the content as it was */ same?: number }

const MAX_FILE = 2_000_000;
const MAX_CELLS = 4_000_000;

function splitLines(s: string): string[] {
  if (s === '') return [];
  const l = s.split('\n');
  if (l[l.length - 1] === '') l.pop();
  return l;
}

/** Line diff: trim the common prefix/suffix, LCS on the middle (or full replace if too large). */
export function diffLines(a: string[], b: string[]): DiffOp[] {
  let pre = 0;
  while (pre < a.length && pre < b.length && a[pre] === b[pre]) pre++;
  let suf = 0;
  while (suf < a.length - pre && suf < b.length - pre && a[a.length - 1 - suf] === b[b.length - 1 - suf]) suf++;
  const am = a.slice(pre, a.length - suf), bm = b.slice(pre, b.length - suf);
  const mid: { op: DiffOp['op']; text: string }[] = [];
  if (am.length * bm.length > MAX_CELLS) {
    for (const t of am) mid.push({ op: '-', text: t });
    for (const t of bm) mid.push({ op: '+', text: t });
  } else {
    const n = am.length, m = bm.length;
    const dp = Array.from({ length: n + 1 }, () => new Uint32Array(m + 1));
    for (let i = n - 1; i >= 0; i--) for (let j = m - 1; j >= 0; j--) dp[i][j] = am[i] === bm[j] ? dp[i + 1][j + 1] + 1 : Math.max(dp[i + 1][j], dp[i][j + 1]);
    let i = 0, j = 0;
    while (i < n || j < m) {
      if (i < n && j < m && am[i] === bm[j]) { mid.push({ op: ' ', text: am[i] }); i++; j++; }
      else if (j < m && (i >= n || dp[i][j + 1] > dp[i + 1][j])) { mid.push({ op: '+', text: bm[j++] }); }
      else { mid.push({ op: '-', text: am[i++] }); }
    }
  }
  const ops: DiffOp[] = [];
  let o = 1, nw = 1;
  const add = (op: DiffOp['op'], text: string) => {
    if (op === ' ') ops.push({ op, text, oldNo: o++, newNo: nw++ });
    else if (op === '-') ops.push({ op, text, oldNo: o++ });
    else ops.push({ op, text, newNo: nw++ });
  };
  for (let k = 0; k < pre; k++) add(' ', a[k]);
  for (const x of mid) add(x.op, x.text);
  for (let k = a.length - suf; k < a.length; k++) add(' ', a[k]);
  return ops;
}

/** Group changed lines into hunks with `ctx` lines of context. */
export function hunks(ops: DiffOp[], ctx = 3): Hunk[] {
  const out: Hunk[] = [];
  const changed = ops.map((x, i) => (x.op !== ' ' ? i : -1)).filter((i) => i >= 0);
  if (!changed.length) return out;
  let start = Math.max(0, changed[0] - ctx), end = Math.min(ops.length - 1, changed[0] + ctx);
  for (const i of changed.slice(1)) {
    if (i - ctx <= end + 1) end = Math.min(ops.length - 1, i + ctx);
    else { out.push({ lines: ops.slice(start, end + 1) }); start = Math.max(0, i - ctx); end = Math.min(ops.length - 1, i + ctx); }
  }
  out.push({ lines: ops.slice(start, end + 1) });
  return out;
}

export function makeView(path: string, before: string, after: string, created: boolean, lineOffset = 0): DiffView {
  const ops = diffLines(splitLines(before), splitLines(after)).map((x) => ({
    ...x, oldNo: x.oldNo && x.oldNo + lineOffset, newNo: x.newNo && x.newNo + lineOffset,
  }));
  return { path, created, added: ops.filter((x) => x.op === '+').length, removed: ops.filter((x) => x.op === '-').length, hunks: hunks(ops) };
}

function readText(p: string): string | undefined {
  try {
    if (!existsSync(p) || statSync(p).size > MAX_FILE) return undefined;
    return readFileSync(p, 'utf8');
  } catch { return undefined; }
}

function bornSince(p: string, t: number): boolean {
  try { const b = statSync(p).birthtimeMs; return b > 0 && b >= t; } catch { return false; }
}

const lineOf = (text: string, idx: number) => text.slice(0, idx).split('\n').length - 1;

interface Pending { abs: string; shown: string; tool: 'edit' | 'write'; input: Record<string, unknown>; before?: string; at: number }

/** Tracks edit/write tool calls between their start and completion. */
export class EditTracker {
  private pending = new Map<string, Pending>();
  /** files this tracker has already seen written (a later same-content write is never "Created") */
  private written = new Set<string>();
  constructor(private cwd: string) {}

  /** Call on `tool_call`. Returns true if the call is a file edit being tracked. */
  start(id: string, title: string, rawInput: unknown): boolean {
    const tool = /^(edit|str_replace|replace)/i.test(title) ? 'edit' : /^write/i.test(title) ? 'write' : undefined;
    const input = rawInput && typeof rawInput === 'object' ? rawInput as Record<string, unknown> : undefined;
    const fp = input && (input.file_path ?? input.path);
    if (!tool || typeof fp !== 'string' || !fp) return false;
    const abs = isAbsolute(fp) ? fp : resolve(this.cwd, fp);
    const rel = relative(this.cwd, abs);
    const shown = rel && !rel.startsWith('..') ? rel : abs;
    this.pending.set(id, { abs, shown, tool, input, before: readText(abs), at: Date.now() });
    return true;
  }

  /** Call when the tool call completes successfully. */
  finish(id: string): DiffView | undefined {
    const p = this.pending.get(id);
    this.pending.delete(id);
    if (!p) return undefined;
    const after = readText(p.abs);
    if (after === undefined) return undefined;
    const known = this.written.has(p.abs);
    this.written.add(p.abs);
    if (p.before !== undefined && p.before !== after) return makeView(p.shown, p.before, after, false);
    // Snapshot missed (file changed before we read it) or a no-op: reconstruct from the arguments.
    if (p.tool === 'write') {
      if (p.before === undefined) return makeView(p.shown, '', after, true);
      // before == after: either the write landed before the snapshot (a new file whose birth time is
      // around this call) or it rewrote the same content. Never call a new file "No changes".
      if (!known && bornSince(p.abs, p.at - 1500)) return makeView(p.shown, '', after, true);
      return { ...makeView(p.shown, p.before, after, false), same: splitLines(after).length };
    }
    const oldS = String(p.input.old_string ?? ''), newS = String(p.input.new_string ?? '');
    const at = after.indexOf(newS);
    return makeView(p.shown, oldS, newS, false, at >= 0 ? lineOf(after, at) : 0);
  }

  drop(id: string): void { this.pending.delete(id); }
}

/** Plain-text rendering for headless output (ANSI colors optional). */
export function renderDiffText(v: DiffView, color: boolean, maxLines = 40): string {
  const R = color ? '\x1b[0m' : '', G = color ? '\x1b[32m' : '', Rd = color ? '\x1b[31m' : '', D = color ? '\x1b[2m' : '';
  const out = [`${D}  ⎿ ${summary(v)}${R}`];
  let n = 0;
  for (const [hi, h] of v.hunks.entries()) {
    if (hi > 0) out.push(`${D}    ⋮${R}`);
    for (const l of h.lines) {
      if (n++ >= maxLines) { out.push(`${D}    … more lines${R}`); return out.join('\n'); }
      const no = String(l.op === '-' ? l.oldNo : l.newNo).padStart(5);
      const c = l.op === '+' ? G : l.op === '-' ? Rd : D;
      out.push(`${c}${no} ${l.op} ${l.text}${R}`);
    }
  }
  return out.join('\n');
}

export function summary(v: DiffView): string {
  const pl = (n: number, w: string) => `${n} ${w}${n === 1 ? '' : 's'}`;
  if (v.created) return `Created ${v.path} (${pl(v.added, 'line')})`;
  if (v.same !== undefined) return `Wrote ${v.path} (${pl(v.same, 'line')}, content unchanged)`;
  if (!v.added && !v.removed) return `No changes to ${v.path}`;
  return `Updated ${v.path} with ${pl(v.added, 'addition')} and ${pl(v.removed, 'removal')}`;
}
