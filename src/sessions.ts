/**
 * Read-only access to the shared harness session logs (default ~/.dsh/sessions; an
 * isolated BS_HOME keeps its own tree), so
 * `sessions list|search|delete`, `export`, `usage`, `--continue` and the resume picker
 * work without starting the backend. Logs are JSONL (one header line, one event per line),
 * usually zstd-compressed as a sequence of frames.
 */
import { randomUUID } from 'node:crypto';
import { existsSync, readdirSync, readFileSync, renameSync, rmdirSync, rmSync, statSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import * as zlib from 'node:zlib';
import { paths, writeJson } from './config.js';
import { isolatedHome, sharedSessionsRoot } from './sync.js';

export interface SessionEvent { type: string; seq?: number; time?: number; data?: any; [k: string]: unknown }
export interface SessionInfo {
  id: string;
  cwd: string;
  createdAt: number;
  updatedAt: number;
  title: string;
  turns: number;
  file: string;
  dir: string;
  firstPrompt: string;
}

const ZSTD_MAGIC = Buffer.from([0x28, 0xb5, 0x2f, 0xfd]);
const zstd = (zlib as unknown as { zstdDecompressSync?: (b: Buffer) => Buffer }).zstdDecompressSync;

/** Decompress a file made of concatenated zstd frames (a magic number inside a frame is skipped over). */
export function decodeLog(buf: Buffer): string {
  if (!buf.subarray(0, 4).equals(ZSTD_MAGIC)) return buf.toString('utf8');
  if (!zstd) throw new Error('this Node has no zstd support (needs Node >= 22.15)');
  const idx: number[] = [];
  for (let i = buf.indexOf(ZSTD_MAGIC); i >= 0; i = buf.indexOf(ZSTD_MAGIC, i + 4)) idx.push(i);
  idx.push(buf.length);
  const out: Buffer[] = [];
  let start = 0;
  for (let k = 1; k < idx.length; k++) {
    try { out.push(zstd(buf.subarray(idx[start], idx[k]))); start = k; } catch { /* frame continues past this magic */ }
  }
  return Buffer.concat(out).toString('utf8');
}

export function sessionsRoot(): string { return sharedSessionsRoot(); }

/** Same directory name the harness uses for a project path. */
export function projectKey(cwd: string): string {
  let readable = '';
  let separatorRun = false;
  for (let i = 0; i < cwd.length; i++) {
    const ch = cwd[i];
    if (ch === '/' || ch === '\\' || ch === ':') {
      if (!separatorRun) readable += '-';
      separatorRun = true;
    } else if (ch !== '~' && /[A-Za-z0-9._-]/.test(ch)) {
      readable += ch;
      separatorRun = false;
    } else {
      readable += '~' + ch.charCodeAt(0).toString(16).toUpperCase().padStart(4, '0');
      separatorRun = false;
    }
  }
  return `--${(readable.replace(/^-+/, '') || 'root').slice(0, 251)}--`;
}

export function sessionTitle(prompt: string, cwd: string): string {
  const line = prompt.replace(/\s+/g, ' ').trim();
  if (line) return line.slice(0, 72);
  const base = cwd.split(/[/\\]/).filter(Boolean).pop();
  return base ? `${base} chat` : 'chat';
}

function firstPromptOf(file: string): string {
  const buf = readFileSync(file);
  const take = (text: string) => {
    for (const line of text.split('\n')) {
      if (!line.includes('user/message')) continue;
      try {
        const row = JSON.parse(line);
        if (row?.type === 'user/message' && row?.data?.source?.kind === 'user') {
          const textOfLine = textOf(row.data.content).replace(/\s+/g, ' ').trim();
          if (textOfLine) return textOfLine;
        }
      } catch { /* a torn line in the first frames is skipped */ }
    }
    return '';
  };
  if (!buf.subarray(0, 4).equals(ZSTD_MAGIC)) return take(buf.toString('utf8'));
  if (!zstd) return '';
  let at = 0;
  let decoded = 0;
  while (at < buf.length && decoded < 200_000) {
    const next = buf.indexOf(ZSTD_MAGIC, at + 4);
    const end = next < 0 ? buf.length : next;
    try {
      const text = zstd(buf.subarray(at, end)).toString('utf8');
      decoded += text.length;
      const hit = take(text);
      if (hit) return hit;
    } catch { /* next frame */ }
    if (next < 0) break;
    at = next;
  }
  return '';
}

function headerOf(file: string): { id?: string; cwd?: string; origin?: string; parentSession?: string; createdAt?: number } | undefined {
  const buf = readFileSync(file);
  let text: string;
  if (!buf.subarray(0, 4).equals(ZSTD_MAGIC)) text = buf.toString('utf8');
  else {
    if (!zstd) return undefined;
    const next = buf.indexOf(ZSTD_MAGIC, 4);
    try { text = zstd(buf.subarray(0, next < 0 ? buf.length : next)).toString('utf8'); } catch { return undefined; }
  }
  try { return JSON.parse(text.split('\n', 1)[0]); } catch { return undefined; }
}

/** Root chats in this folder and below it. Header and mtime only, so the picker does not decode every log. */
export function resumeCandidates(cwd: string): SessionInfo[] {
  const root = sessionsRoot();
  if (!existsSync(root)) return [];
  const key = projectKey(resolve(cwd));
  const child = key.slice(0, -2) + '-';
  const titles = customTitles();
  const out: SessionInfo[] = [];
  let projs: string[];
  try { projs = readdirSync(root); } catch { return []; }
  for (const proj of projs) {
    if (proj !== key && !proj.startsWith(child)) continue;
    const pdir = join(root, proj);
    let entries: string[];
    try { entries = readdirSync(pdir); } catch { continue; }
    for (const id of entries) {
      const dir = join(pdir, id);
      const file = logFile(dir);
      if (!file) continue;
      const header = headerOf(file);
      if (!header?.id || header.origin === 'subagent' || header.parentSession) continue;
      let updatedAt = 0;
      try { updatedAt = statSync(file).mtimeMs; } catch { continue; }
      const prompt = firstPromptOf(file);
      out.push({
        id: header.id, cwd: header.cwd ?? '', createdAt: header.createdAt ?? 0, updatedAt,
        title: titles[header.id] || sessionTitle(prompt, header.cwd ?? ''), turns: 0, file, dir, firstPrompt: prompt,
      });
    }
  }
  return out.sort((a, b) => b.updatedAt - a.updatedAt);
}

/** A chat with no workspace gets one, keyed by its folder. Existing rows are kept. */
export function ensureWorkspaces(sessions: { id: string; cwd: string }[]): number {
  if (isolatedHome()) return 0;
  const file = join(homedir(), '.dsh', 'storages', 'workspace.json');
  if (!existsSync(file)) return 0;
  let doc: { global?: { workspaceIds?: string[] }; tables?: { workspaces?: Record<string, { path: string; title: string; sessionIds: string[]; createdAt: string; updatedAt: string }> } };
  try { doc = JSON.parse(readFileSync(file, 'utf8')); } catch { return 0; }
  const table = doc.tables?.workspaces ?? {};
  const byPath = new Map(Object.values(table).map((row) => [resolve(row.path), row]));
  const owned = new Set(Object.values(table).flatMap((row) => row.sessionIds));
  const ids = doc.global?.workspaceIds ?? [];
  let added = 0;
  const groups = new Map<string, string[]>();
  for (const s of sessions) {
    if (!s.cwd || !existsSync(s.cwd)) continue;
    const path = resolve(s.cwd);
    const list = groups.get(path) ?? [];
    if (!owned.has(s.id)) list.push(s.id);
    groups.set(path, list);
  }
  for (const [path, sessionIds] of groups) {
    const row = byPath.get(path);
    if (row) {
      for (const id of sessionIds) if (!row.sessionIds.includes(id)) row.sessionIds.push(id);
      continue;
    }
    const id = randomUUID();
    const now = new Date().toISOString();
    table[id] = { path, title: path.split('/').filter(Boolean).pop() ?? path, sessionIds, createdAt: now, updatedAt: now };
    ids.unshift(id);
    added++;
  }
  if (!added) return 0;
  doc.tables = { ...doc.tables, workspaces: table };
  doc.global = { ...doc.global, workspaceIds: ids };
  const tmp = file + '.tmp';
  writeFileSync(tmp, JSON.stringify(doc, null, 2) + '\n');
  renameSync(tmp, file);
  return added;
}
const titlesFile = () => join(paths.home, 'session-titles.json');
export function customTitles(): Record<string, string> {
  try { return JSON.parse(readFileSync(titlesFile(), 'utf8')); } catch { return {}; }
}
export function renameSession(id: string, title: string): void {
  const t = customTitles();
  if (!title && !(id in t)) return; // nothing to clear: skip the read-modify-write (B36: concurrent hangups)
  if (title) t[id] = title; else delete t[id];
  writeJson(titlesFile(), t, 0o600);
}

function logFile(dir: string): string | undefined {
  let best: { f: string; v: number } | undefined;
  let names: string[];
  try { names = readdirSync(dir); } catch { return undefined; } // deleted under us by another bs process
  for (const f of names) {
    const m = /^session(?:\.v(\d+))?\.jsonl(\.zstd)?$/.exec(f);
    if (m) { const v = Number(m[1] ?? 0); if (!best || v > best.v) best = { f: join(dir, f), v }; }
  }
  return best?.f;
}

export function readEvents(file: string): { header: any; events: SessionEvent[] } {
  const lines = decodeLog(readFileSync(file)).split('\n').filter(Boolean);
  const parsed = lines.map((l) => { try { return JSON.parse(l); } catch { return undefined; } }).filter(Boolean);
  const header = parsed[0]?.type === 'session' ? parsed.shift() : {};
  return { header, events: parsed as SessionEvent[] };
}

export function textOf(content: unknown): string {
  if (!Array.isArray(content)) return typeof content === 'string' ? content : '';
  return content.map((c: any) => (c?.type === 'text' ? String(c.text ?? '') : '')).join('');
}

const summaryCache = new Map<string, { sig: string; info: SessionInfo | undefined }>();

/**
 * Summaries kept on disk between runs, keyed by log file and its mtime:size. Listing 260 sessions decoded every
 * log (6 s); with the index only new or changed logs are read. Custom titles are applied on top, never stored.
 */
const indexFile = () => join(paths.home, 'session-index.json');
let diskIndex: Record<string, { sig: string; info: SessionInfo | null }> | undefined;
let indexDirty = false;
function loadIndex(): Record<string, { sig: string; info: SessionInfo | null }> {
  if (!diskIndex) { try { diskIndex = JSON.parse(readFileSync(indexFile(), 'utf8')); } catch { diskIndex = {}; } }
  return diskIndex!;
}
function saveIndex(): void {
  if (!indexDirty || !diskIndex) return;
  indexDirty = false;
  try { writeJson(indexFile(), diskIndex, 0o600); } catch { /* read-only home: the index is only a speed-up */ }
}

function summarize(dir: string): SessionInfo | undefined {
  const file = logFile(dir);
  if (!file) return undefined;
  let sig = '';
  try { const st = statSync(file); sig = `${st.mtimeMs}:${st.size}`; } catch { return undefined; }
  const hit = summaryCache.get(file);
  if (hit?.sig === sig) return hit.info && withCustomTitle(hit.info);
  const disk = loadIndex()[file];
  if (disk?.sig === sig) {
    summaryCache.set(file, { sig, info: disk.info ?? undefined });
    return disk.info ? withCustomTitle(disk.info) : undefined;
  }
  const remember = (info: SessionInfo | undefined) => { summaryCache.set(file, { sig, info }); loadIndex()[file] = { sig, info: info ?? null }; indexDirty = true; };
  let header: any; let events: SessionEvent[];
  try { ({ header, events } = readEvents(file)); } catch { remember(undefined); return undefined; }
  if (!header?.id || header.origin === 'subagent' || header.parentSession) { remember(undefined); return undefined; }
  let title = ''; let turns = 0; let firstPrompt = '';
  for (const e of events) {
    if (e.type === 'session/title' && e.data?.title) title = String(e.data.title);
    if (e.type === 'turn/end' && e.data?.reason?.kind === 'completed') turns++;
    if (!firstPrompt && e.type === 'user/message' && e.data?.source?.kind === 'user') firstPrompt = textOf(e.data.content).slice(0, 200);
  }
  let updatedAt: number;
  try { updatedAt = statSync(file).mtimeMs; } catch { return undefined; }
  const info = { id: header.id, cwd: header.cwd ?? '', createdAt: header.createdAt ?? 0, updatedAt, title: title || firstPrompt.slice(0, 40) || '(untitled)', turns, file, dir, firstPrompt };
  remember(info);
  return withCustomTitle(info);
}

let titlesNow: Record<string, string> | undefined;
function withCustomTitle(info: SessionInfo): SessionInfo {
  const custom = (titlesNow ?? customTitles())[info.id];
  return custom ? { ...info, title: custom } : info;
}

/** Root sessions, newest activity first. `cwd` keeps only sessions started in that directory. */
export function listSessions(opts: { cwd?: string } = {}): SessionInfo[] {
  const root = sessionsRoot();
  if (!existsSync(root)) return [];
  const out: SessionInfo[] = [];
  let projs;
  try { projs = readdirSync(root, { withFileTypes: true }); } catch { return []; }
  titlesNow = customTitles();
  for (const proj of projs) {
    if (!proj.isDirectory() || proj.name.startsWith('.')) continue;
    const pdir = join(root, proj.name);
    let entries;
    // Another bs process may delete a session or project folder while we scan (B36), so a vanished entry is skipped, never fatal.
    try { entries = readdirSync(pdir, { withFileTypes: true }); } catch { continue; }
    for (const s of entries) {
      if (!s.isDirectory()) continue;
      const info = summarize(join(pdir, s.name));
      if (info && (!opts.cwd || resolve(info.cwd) === resolve(opts.cwd))) out.push(info);
    }
  }
  titlesNow = undefined;
  // Logs that are gone (deleted sessions) leave the index too.
  const idx = loadIndex();
  const live = new Set(out.map((x) => x.file));
  for (const f of Object.keys(idx)) if (idx[f].info && !live.has(f) && !existsSync(f)) { delete idx[f]; indexDirty = true; }
  saveIndex();
  return out.sort((a, b) => b.updatedAt - a.updatedAt);
}

/** By full id, unique id prefix, or exact (case-insensitive) title. */
/**
 * Resolve a session reference the way `sessions search` would, best tier first: exact id, unique id prefix,
 * exact title, title prefix, title substring, every word in the title (any order; the full first prompt counts as title), then message text.
 * Within a tier the newest session wins; `matches` lists the whole tier so callers can say it was ambiguous.
 */
export function findSessionMatches(ref: string): { session?: SessionInfo; matches: SessionInfo[]; how: string } {
  const q = ref.trim().toLowerCase();
  if (!q) return { matches: [], how: 'none' };
  // A full id is read from its own folder. Listing every session first decodes every log, seconds on a big store.
  const file = sessionFile(ref.trim());
  const byId = file ? summarize(dirname(file)) : undefined;
  if (byId) return { session: byId, matches: [byId], how: 'id' };
  const all = listSessions();
  const words = q.split(/\s+/).filter(Boolean);
  const tiers: [string, (s: SessionInfo) => boolean][] = [
    ['id prefix', (s) => s.id.startsWith(ref.trim())],
    ['title', (s) => s.title.toLowerCase() === q],
    ['title prefix', (s) => s.title.toLowerCase().startsWith(q)],
    ['title substring', (s) => s.title.toLowerCase().includes(q) || (s.firstPrompt ?? '').toLowerCase().includes(q)],
    ['title words', (s) => { const t = `${s.title} ${s.firstPrompt ?? ''}`.toLowerCase(); return words.every((w) => t.includes(w)); }],
  ];
  for (const [how, f] of tiers) {
    const m = all.filter(f);
    if (m.length) return { session: m[0], matches: m, how };
  }
  const byText = searchSessions(ref.trim()).map((h) => h.s);
  if (byText.length) return { session: byText[0], matches: byText, how: 'message text' };
  return { matches: [], how: 'none' };
}

/** Log path for a session id. Directory names only, so a watch does not decode every log. */
export function sessionFile(id: string): string | undefined {
  const root = sessionsRoot();
  if (!id || !existsSync(root)) return undefined;
  let projects: string[];
  try { projects = readdirSync(root); } catch { return undefined; }
  for (const proj of projects) {
    if (proj.startsWith('.')) continue;
    const dir = join(root, proj, id);
    let names: string[];
    try { names = readdirSync(dir); } catch { continue; }
    const file = names.filter((n) => /^session(?:\.v\d+)?\.jsonl(?:\.zstd)?$/.test(n)).sort().at(-1);
    if (file) return join(dir, file);
  }
  return undefined;
}

export function findSession(ref: string): SessionInfo | undefined {
  const file = sessionFile(ref.trim());
  if (file) return summarize(dirname(file));
  return findSessionMatches(ref).session;
}

export function searchSessions(q: string): { s: SessionInfo; hit: string }[] {
  const needle = q.toLowerCase();
  const out: { s: SessionInfo; hit: string }[] = [];
  for (const s of listSessions()) {
    if (s.title.toLowerCase().includes(needle)) { out.push({ s, hit: s.title }); continue; }
    const { events } = readEvents(s.file);
    for (const e of events) {
      if (e.type !== 'user/message' && e.type !== 'assistant/message') continue;
      if (e.type === 'user/message' && e.data?.source?.kind !== 'user') continue;
      const t = textOf(e.type === 'user/message' ? e.data?.content : e.data?.message?.content);
      const i = t.toLowerCase().indexOf(needle);
      if (i >= 0) { out.push({ s, hit: t.slice(Math.max(0, i - 40), i + 60).replace(/\s+/g, ' ') }); break; }
    }
  }
  return out;
}

/** Remove a session that has no prompt and no tool call. A stopped run keeps its log so it can be resumed. True if removed. */
export function dropEmptySession(id: string | undefined): boolean {
  if (!id) return false;
  const dir = sessionDirById(id);
  if (!dir) return false;
  const file = logFile(dir);
  if (!file) return false;
  let events: SessionEvent[] = [];
  try { events = readEvents(file).events; } catch { return false; }
  if (events.some((e) => e.type === 'user/message' || e.type === 'tool/call' || e.type === 'assistant/message' || e.type === 'turn/start')) return false;
  const s = summarize(dir);
  if (!s || s.id !== id) return false;
  try { deleteSession(s); return true; } catch { return false; }
}

/** The folder of session `id` (harness layout: sessions/<project>/<id>), without reading any other session. */
export function sessionDirById(id: string): string | undefined {
  if (!/^[\w-]+$/.test(id)) return undefined;
  const root = sessionsRoot();
  let projs: string[];
  try { projs = readdirSync(root); } catch { return undefined; }
  for (const p of projs) {
    if (p.startsWith('.')) continue;
    const d = join(root, p, id);
    if (existsSync(d)) return d;
  }
  return undefined;
}

/** `2026-10-23 21:27:11 CEST (UTC+02:00)`: local wall time with its zone, for exports. */
export function localStamp(t: number | string): string {
  const d = new Date(t);
  if (Number.isNaN(d.getTime())) return String(t);
  const p = (n: number) => String(n).padStart(2, '0');
  const off = -d.getTimezoneOffset(); const a = Math.abs(off);
  const tz = d.toLocaleTimeString('en-GB', { timeZoneName: 'short' }).split(' ').pop();
  return `${d.getFullYear()}-${p(d.getMonth() + 1)}-${p(d.getDate())} ${p(d.getHours())}:${p(d.getMinutes())}:${p(d.getSeconds())} ${tz} (UTC${off >= 0 ? '+' : '-'}${p(Math.floor(a / 60))}:${p(a % 60)})`;
}

export function deleteSession(s: SessionInfo): void {
  if (!resolve(s.dir).startsWith(resolve(sessionsRoot()) + '/')) throw new Error('refusing to delete outside the sessions folder');
  // Atomic: rename the folder out of the project first, so no other process ever sees a half-deleted session, then remove it.
  const trash = join(sessionsRoot(), `.deleting-${process.pid}-${Date.now()}-${s.id}`);
  let gone = false;
  try { renameSync(s.dir, trash); } catch (e: any) { if (e?.code === 'ENOENT') gone = true; else throw e; }
  if (!gone) rmSync(trash, { recursive: true, force: true });
  // rmdir (not rm -r) only removes the project folder when it is really empty, so a session another process just created survives.
  try { rmdirSync(proj_of(s.dir)); } catch { /* not empty, or already gone */ }
  try { renameSession(s.id, ''); } catch { /* titles file busy: a stale title for a missing id is harmless */ }
}
function proj_of(dir: string): string { return resolve(dir, '..'); }

export interface TurnUsage { turn: number; input: number; output: number; total: number; models: string[] }
export function sessionUsage(s: SessionInfo): { turns: TurnUsage[]; input: number; output: number; total: number } {
  const { events } = readEvents(s.file);
  const by = new Map<number, TurnUsage>();
  for (const e of events) {
    if (e.type !== 'assistant/message' && e.type !== 'assistant/attempt') continue;
    const u = e.data?.usage ?? lastUsage(e.data?.stream);
    if (!u) continue;
    const turn = Number(e.data?.turn ?? 0);
    const t = by.get(turn) ?? { turn, input: 0, output: 0, total: 0, models: [] };
    t.input += u.inputTokens ?? 0; t.output += u.outputTokens ?? 0; t.total += u.totalTokens ?? ((u.inputTokens ?? 0) + (u.outputTokens ?? 0));
    const model = e.data?.message?.source?.model;
    if (model && !t.models.includes(model)) t.models.push(model);
    by.set(turn, t);
  }
  const turns = [...by.values()].sort((a, b) => a.turn - b.turn);
  return { turns, input: sum(turns, 'input'), output: sum(turns, 'output'), total: sum(turns, 'total') };
}
function lastUsage(stream: any): any {
  if (!Array.isArray(stream)) return undefined;
  for (let i = stream.length - 1; i >= 0; i--) if (stream[i]?.chunk?.type === 'usage') return stream[i].chunk.usage;
  return undefined;
}
function sum(ts: TurnUsage[], k: 'input' | 'output' | 'total'): number { return ts.reduce((a, t) => a + t[k], 0); }

/** Markdown transcript: user prompts, assistant replies, tool calls and results. Failed attempts that BS dropped are left out. */
/** User prompts and assistant answers of a saved session, in order (failed turns skipped). */
export function sessionMessages(s: SessionInfo): { role: 'user' | 'assistant'; text: string }[] {
  const { events } = readEvents(s.file);
  const failed = new Set(events.filter((e) => e.type === 'turn/end' && e.data?.reason?.kind !== 'completed').map((e) => e.data?.turn));
  const out: { role: 'user' | 'assistant'; text: string }[] = [];
  let turn = 0;
  for (const e of events) {
    if (e.type === 'turn/start') turn = e.data?.turn ?? turn;
    if (failed.has(turn)) continue;
    if (e.type === 'user/message' && e.data?.source?.kind === 'user') out.push({ role: 'user', text: textOf(e.data.content) });
    else if (e.type === 'assistant/message') { const t = textOf(e.data?.message?.content); if (t.trim()) out.push({ role: 'assistant', text: t }); }
  }
  return out;
}

export function exportMarkdown(s: SessionInfo): string {
  const { events } = readEvents(s.file);
  const out: string[] = [`# ${s.title}`, '', `- session: ${s.id}`, `- cwd: ${s.cwd}`, `- started: ${localStamp(s.createdAt)}`, ''];
  const failedTurns = new Set(events.filter((e) => e.type === 'turn/end' && e.data?.reason?.kind !== 'completed').map((e) => e.data?.turn));
  let turn = 0;
  for (const e of events) {
    if (e.type === 'turn/start') turn = e.data?.turn ?? turn;
    if (failedTurns.has(turn)) continue;
    if (e.type === 'user/message' && e.data?.source?.kind === 'user') out.push('## User', '', textOf(e.data.content), '');
    else if (e.type === 'assistant/message') {
      const msg = e.data?.message;
      const text = textOf(msg?.content);
      if (text.trim()) out.push(`## Assistant${msg?.source?.model ? ` (${msg.source.model})` : ''}`, '', text, '');
      for (const c of msg?.content ?? []) if (c?.type === 'toolCall' || c?.type === 'tool_call') out.push(`### Tool call: ${c.name ?? c.toolName ?? 'tool'}`, '', '```json', JSON.stringify(c.arguments ?? c.input ?? {}, null, 2).slice(0, 4000), '```', '');
    } else if (e.type === 'tool/result') {
      const m = e.data?.message;
      const text = textOf(m?.content);
      out.push(`### Tool result${m?.isError ? ' (error)' : ''}`, '', '```', text.slice(0, 4000), '```', '');
    }
  }
  return out.join('\n');
}

export function exportJson(s: SessionInfo): string {
  const { header, events } = readEvents(s.file);
  return JSON.stringify({ header, events }, null, 2);
}

export function writeExport(text: string, file: string): void { writeFileSync(file, text, { mode: 0o600 }); }

/** Disk use of BS_HOME by area (bytes). */
export function diskUsage(): { area: string; path: string; bytes: number }[] {
  const size = (p: string): number => {
    try {
      const st = statSync(p);
      if (!st.isDirectory()) return st.size;
      return readdirSync(p).reduce((a, n) => a + size(join(p, n)), 0);
    } catch { return 0; }
  };
  const h = paths.harnessHome;
  return [
    { area: 'sessions', path: sessionsRoot(), bytes: size(sessionsRoot()) },
    { area: 'session cache', path: join(h, 'storages'), bytes: size(join(h, 'storages')) },
    { area: 'worktrees', path: join(paths.home, 'worktrees'), bytes: size(join(paths.home, 'worktrees')) },
    { area: 'logs', path: paths.logs, bytes: size(paths.logs) },
    { area: 'cache', path: paths.cache, bytes: size(paths.cache) },
    { area: 'skills', path: paths.userSkills, bytes: size(paths.userSkills) },
    { area: 'total', path: paths.home, bytes: size(paths.home) },
  ];
}
