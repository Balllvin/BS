/**
 * Shared chat store with the DeepSeek Harness app.
 *
 * The store is the harness session tree (`~/.dsh/sessions`, or `BS_SESSION_STORE`).
 * Isolated test homes (`BS_HOME` not `~/.bs`) keep `BS_HOME/harness/sessions`
 * unless `BS_SESSION_STORE` is set, so the suite never touches the real tree.
 *
 * Writes take the same `session.lock` flock the harness holds, only for the
 * append. A torn tail is cut back to the last newline before the new line is
 * added. Message ids are stable; a second write of the same id is a no-op.
 */
import { spawn } from 'node:child_process';
import { watch, type FSWatcher, mkdirSync, readdirSync, existsSync, statSync, renameSync, readFileSync, writeFileSync, openSync, writeSync, fsyncSync, closeSync, appendFileSync } from 'node:fs';

import { homedir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import * as zlib from 'node:zlib';
import { paths } from './config.js';

export interface SyncMessage {
  id: string;
  seq: number;
  role: 'user' | 'assistant' | 'tool';
  text: string;
  toolName?: string;
  callId?: string;
}

const ZSTD_MAGIC = Buffer.from([0x28, 0xb5, 0x2f, 0xfd]);

/** True when this process must not touch `~/.bs` or `~/.dsh` (the test suite). */
export function isolatedHome(): boolean {
  const home = process.env.BS_HOME;
  if (!home) return false;
  return resolve(home) !== resolve(join(homedir(), '.bs'));
}

/** The one session tree both apps read. */
export function sharedSessionsRoot(): string {
  if (process.env.BS_SESSION_STORE) return process.env.BS_SESSION_STORE;
  if (isolatedHome()) return join(paths.harnessHome, 'sessions');
  return join(homedir(), '.dsh', 'sessions');
}

function textOf(content: unknown): string {
  if (!Array.isArray(content)) return typeof content === 'string' ? content : '';
  return content.map((c: any) => (c?.type === 'text' ? String(c.text ?? '') : '')).join('');
}

/** Messages a reader should show, in log order. Ids are stable across both apps. */
export function messagesOf(events: { type?: string; seq?: number; data?: any }[]): SyncMessage[] {
  const out: SyncMessage[] = [];
  for (const e of events) {
    const seq = typeof e.seq === 'number' ? e.seq : out.length;
    if (e.type === 'user/message' && e.data?.source?.kind === 'user') {
      const text = textOf(e.data.content);
      out.push({ id: String(e.data.id ?? `seq:${seq}:user`), seq, role: 'user', text });
    } else if (e.type === 'assistant/message') {
      const msg = e.data?.message;
      const text = textOf(msg?.content);
      if (text.trim()) out.push({ id: String(msg?.id ?? `seq:${seq}:assistant`), seq, role: 'assistant', text });
      for (const c of msg?.content ?? []) {
        if (c?.type !== 'toolCall' && c?.type !== 'tool_call') continue;
        const callId = String(c.id ?? c.toolCallId ?? `seq:${seq}:call`);
        out.push({
          id: callId, seq, role: 'tool', text: '',
          toolName: String(c.name ?? c.toolName ?? 'tool'),
          callId,
        });
      }
    } else if (e.type === 'tool/call') {
      const callId = String(e.data?.callId ?? `seq:${seq}:call`);
      out.push({
        id: callId, seq, role: 'tool',
        text: typeof e.data?.arguments === 'string' ? e.data.arguments : JSON.stringify(e.data?.arguments ?? {}),
        toolName: String(e.data?.name ?? 'tool'),
        callId,
      });
    } else if (e.type === 'tool/result') {
      const callId = String(e.data?.message?.toolCallId ?? e.data?.message?.source?.callId ?? `seq:${seq}:result`);
      out.push({ id: `${callId}:result`, seq, role: 'tool', text: textOf(e.data?.message?.content), toolName: 'result', callId });
    }
  }
  return out;
}

/**
 * Log messages not already on screen. A shown row consumes one log row of the
 * same role and text, so a repeated prompt from the other app still appears.
 */
export function extraMessages(log: readonly SyncMessage[], shown: readonly { role: string; text: string }[]): SyncMessage[] {
  const used = shown.map((s) => ({ role: s.role, text: s.text, taken: false }));
  const extra: SyncMessage[] = [];
  for (const m of log) {
    const hit = used.find((s) => !s.taken && s.role === m.role && s.text === m.text);
    if (hit) hit.taken = true;
    else extra.push(m);
  }
  return extra;
}

function decodeLog(buf: Buffer): string {
  if (!buf.subarray(0, 4).equals(ZSTD_MAGIC)) return buf.toString('utf8');
  const zstd = (zlib as unknown as { zstdDecompressSync?: (b: Buffer) => Buffer }).zstdDecompressSync;
  if (!zstd) return '';
  const idx: number[] = [];
  for (let i = buf.indexOf(ZSTD_MAGIC); i >= 0; i = buf.indexOf(ZSTD_MAGIC, i + 4)) idx.push(i);
  idx.push(buf.length);
  const out: Buffer[] = [];
  let start = 0;
  for (let k = 1; k < idx.length; k++) {
    try { out.push(zstd(buf.subarray(idx[start], idx[k]))); start = k; } catch { /* frame continues */ }
  }
  return Buffer.concat(out).toString('utf8');
}

function parseEvents(file: string): { type?: string; seq?: number; data?: any }[] {
  if (!existsSync(file)) return [];
  const lines = decodeLog(readFileSync(file)).split('\n').filter(Boolean);
  return lines.map((l) => { try { return JSON.parse(l); } catch { return undefined; } }).filter(Boolean) as { type?: string; seq?: number; data?: any }[];
}

/** A background subagent settling, as the harness tells the parent ("Background subagent <id> failed…"). */
export interface SubagentSettle { childId: string; ok: boolean; at: number; text?: string }

/** Settle notices plus the last message each child relayed to the parent (its answer). */
export function settlesOf(events: { type?: string; seq?: number; time?: number; data?: any }[]): SubagentSettle[] {
  const relay = new Map<string, string>();
  const out = new Map<string, SubagentSettle>();
  for (const e of events) {
    if (e.type !== 'user/message') continue;
    const src = e.data?.source;
    const child = typeof src?.senderSessionId === 'string' ? src.senderSessionId : undefined;
    if (!child) continue;
    const text = textOf(e.data.content);
    if (src.kind === 'agent-message') relay.set(child, text.replace(/^Agent\s+\S+\s+sent a message:\s*/i, '').trim());
    else if (src.kind === 'subagent-settled' && !out.has(child)) {
      const summary = String(src.summary ?? text);
      out.set(child, { childId: child, ok: /\bfinished\b/i.test(summary) && !/failed|stopped|declined|ran out/i.test(summary), at: typeof e.time === 'number' ? e.time : Date.now() });
    }
  }
  return [...out.values()].map((s) => ({ ...s, text: relay.get(s.childId) }));
}

/** Messages and subagent settles from one read of the log. */
export function readSyncLog(file: string): { messages: SyncMessage[]; settles: SubagentSettle[] } {
  const parsed = parseEvents(file);
  const events = parsed[0]?.type === 'session' ? parsed.slice(1) : parsed;
  return { messages: messagesOf(events), settles: settlesOf(events) };
}

export function readSyncMessages(file: string): SyncMessage[] {
  const parsed = parseEvents(file);
  const header = parsed[0]?.type === 'session' ? parsed.slice(1) : parsed;
  return messagesOf(header);
}

/** fs.watch plus a 1s poll. `close` stops both. */
export function watchPath(target: string, onChange: () => void): { close(): void } {
  let closed = false;
  let timer: ReturnType<typeof setTimeout> | undefined;
  const fire = () => {
    if (closed) return;
    if (timer) clearTimeout(timer);
    timer = setTimeout(() => { if (!closed) onChange(); }, 40);
  };
  let watcher: FSWatcher | undefined;
  let recursive = false;
  try { recursive = statSync(target).isDirectory(); } catch { /* missing: poll until it exists */ }
  try { watcher = watch(target, { recursive }, fire); } catch { /* poll covers a missing watch */ }
  watcher?.on('error', () => { /* the poll still runs */ });
  let stamp = signature(target);
  const poll = setInterval(() => {
    const next = signature(target);
    if (next !== stamp) { stamp = next; fire(); }
  }, 1000);
  poll.unref?.();
  return {
    close() {
      closed = true;
      if (timer) clearTimeout(timer);
      clearInterval(poll);
      watcher?.close();
    },
  };
}

function signature(target: string): string {
  const parts: string[] = [];
  const walk = (dir: string, depth: number) => {
    let names: string[];
    try { names = readdirSync(dir); } catch { return; }
    for (const name of names) {
      if (name.startsWith('.')) continue;
      const p = join(dir, name);
      let st;
      try { st = statSync(p); } catch { continue; }
      if (st.isDirectory()) { if (depth < 3) walk(p, depth + 1); }
      else parts.push(`${p}:${st.mtimeMs}:${st.size}`);
    }
  };
  try {
    const st = statSync(target);
    if (st.isDirectory()) walk(target, 0);
    else parts.push(`${target}:${st.mtimeMs}:${st.size}`);
  } catch { return ''; }
  return parts.sort().join('\n');
}

const LOCK_PY = `
import fcntl, os, sys
fd = os.open(sys.argv[1], os.O_RDWR | os.O_CREAT, 0o600)
fcntl.flock(fd, fcntl.LOCK_EX)
sys.stdout.write("1\\n")
sys.stdout.flush()
sys.stdin.read()
fcntl.flock(fd, fcntl.LOCK_UN)
os.close(fd)
`;

/** Hold `session.lock` for `fn`. Same flock the harness writer uses. */
export async function withSessionLock(dir: string, fn: () => void): Promise<void> {
  mkdirSync(dir, { recursive: true, mode: 0o700 });
  const lock = join(dir, 'session.lock');
  const child = spawn('python3', ['-c', LOCK_PY, lock], { stdio: ['pipe', 'pipe', 'pipe'] });
  const ready = new Promise<void>((resolve, reject) => {
    let buf = '';
    const timer = setTimeout(() => reject(new Error('session lock timed out')), 15000);
    child.stdout?.on('data', (c: Buffer) => {
      buf += c.toString();
      if (buf.includes('1')) { clearTimeout(timer); resolve(); }
    });
    child.on('error', (err) => { clearTimeout(timer); reject(err); });
    child.on('exit', (code) => {
      clearTimeout(timer);
      if (!buf.includes('1')) reject(new Error(`session lock exited ${code}`));
    });
  });
  try {
    await ready;
    fn();
  } finally {
    child.stdin?.end();
    await new Promise((resolve) => child.once('exit', resolve));
  }
}

function frameFor(file: string, line: string): Buffer {
  const raw = Buffer.from(line.endsWith('\n') ? line : line + '\n');
  if (!file.endsWith('.zstd') && !(existsSync(file) && readFileSync(file).subarray(0, 4).equals(ZSTD_MAGIC))) return raw;
  return zlib.zstdCompressSync(raw, { params: { [zlib.constants.ZSTD_c_checksumFlag]: 1 } });
}

/**
 * Append one message if its id is not already in the log.
 * @returns whether a new row was written.
 */
export async function appendMessage(file: string, message: { id: string; role: 'user' | 'assistant'; text: string }): Promise<boolean> {
  const dir = dirname(file);
  let wrote = false;
  await withSessionLock(dir, () => {
    const events = parseEvents(file);
    const known = messagesOf(events.filter((e) => e.type !== 'session'));
    if (known.some((m) => m.id === message.id)) return;
    const seq = events.reduce((n, e) => typeof e.seq === 'number' ? Math.max(n, e.seq + 1) : n, 0);
    const row = message.role === 'user'
      ? { type: 'user/message', seq, time: Date.now(), data: { role: 'user', id: message.id, content: [{ type: 'text', text: message.text }], source: { kind: 'user' } }, surfaceOp: 'append' }
      : { type: 'assistant/message', seq, time: Date.now(), data: { turn: 1, step: 1, message: { role: 'assistant', id: message.id, content: [{ type: 'text', text: message.text }], source: { kind: 'model' } }, stream: [{ type: 'text-chunks', time0: Date.now(), index: 0, dt: [0], texts: [message.text] }] }, surfaceOp: 'append' };
    const line = JSON.stringify(row) + '\n';
    const payload = frameFor(file, line);
    mkdirSync(dir, { recursive: true, mode: 0o700 });
    // Repair a torn plaintext tail, then append one complete frame or line.
    if (existsSync(file) && !file.endsWith('.zstd')) {
      const cur = readFileSync(file);
      if (cur.length && !cur.subarray(0, 4).equals(ZSTD_MAGIC) && !cur.subarray(-1).equals(Buffer.from('\n'))) {
        const cut = cur.lastIndexOf(0x0a);
        writeFileSync(file, cut >= 0 ? cur.subarray(0, cut + 1) : Buffer.alloc(0));
      }
    }
    const fd = openSync(file, 'a', 0o600);
    try { writeSync(fd, payload); fsyncSync(fd); } finally { closeSync(fd); }
    wrote = true;
  });
  return wrote;
}

/**
 * Tell the running harness app to watch the shared store. No-op for isolated
 * homes and when `BS_SESSION_STORE` is set, so tests never edit `~/.dsh`.
 */
/** Tell the harness app a session changed. One small file, not a tree walk. */
export function noteSession(id: string): void {
  if (!id || isolatedHome() || process.env.BS_SESSION_STORE) return;
  const file = join(homedir(), '.dsh', 'bs-sync-notice');
  mkdirSync(dirname(file), { recursive: true, mode: 0o700 });
  appendFileSync(file, `${id}\n`, { mode: 0o600 });
}

/** The watch entry's `name:` set to this install's plugin. Other lines and entries are kept. Pure. */
export function refreshWatchEntry(text: string, pluginHref: string): string {
  const lines = text.split('\n');
  const at = lines.findIndex((l) => /^\s*-?\s*id:\s*["']?bs-session-watch["']?\s*$/.test(l));
  if (at < 0) return text;
  const indent = (lines[at].match(/^\s*/)?.[0].length ?? 0) + (/^\s*-/.test(lines[at]) ? 2 : 0);
  const want = `${' '.repeat(indent)}name: ${JSON.stringify(pluginHref)}`;
  for (let i = at + 1; i < lines.length; i++) {
    const l = lines[i];
    const lead = l.match(/^\s*/)?.[0].length ?? 0;
    if (l.trim() && (lead < indent || /^\s*-/.test(l) && lead <= indent)) break;
    if (lead === indent && /^\s*name:/.test(l)) {
      // A folded scalar (`name: >-`) continues on deeper lines: drop them too.
      let end = i + 1;
      while (end < lines.length && lines[end].trim() && (lines[end].match(/^\s*/)?.[0].length ?? 0) > indent) end++;
      if (end === i + 1 && l === want) return text;
      lines.splice(i, end - i, want);
      return lines.join('\n');
    }
  }
  lines.splice(at + 1, 0, want);
  return lines.join('\n');
}

/**
 * The harness app's subagent limit set to `n` (its own default is 8, and a 9th live subagent fails). Adds the
 * entry when absent, else rewrites its maxActiveSubagents line. Other lines and entries are kept. Pure.
 */
export function withSubagentLimit(text: string, n: number): string {
  const want = `    maxActiveSubagents: ${n}`;
  const lines = text.split('\n');
  const at = lines.findIndex((l) => /^- id:\s*["']?subagent["']?\s*$/.test(l));
  if (at < 0) {
    const trimmed = text.trim();
    const block = `- id: subagent\n  config:\n${want}\n`;
    return !trimmed || trimmed === '[]' ? block : `${text.replace(/\s*$/, '\n')}${block}`;
  }
  let end = at + 1;
  while (end < lines.length && !/^\S/.test(lines[end])) end++;
  const i = lines.slice(at + 1, end).findIndex((l) => /^\s+maxActiveSubagents:/.test(l));
  if (i >= 0) { if (lines[at + 1 + i] === want) return text; lines[at + 1 + i] = want; return lines.join('\n'); }
  const c = lines.slice(at + 1, end).findIndex((l) => /^  config:\s*$/.test(l));
  if (c >= 0) lines.splice(at + 2 + c, 0, want); else lines.splice(at + 1, 0, '  config:', want);
  return lines.join('\n');
}

export function installDesktopWatch(pluginHref: string, maxSubagents = 40): void {
  if (isolatedHome() || process.env.BS_SESSION_STORE) return;
  const file = join(homedir(), '.dsh', 'cordis.patch.yml');
  mkdirSync(dirname(file), { recursive: true, mode: 0o700 });
  let text = '';
  try { text = readFileSync(file, 'utf8'); } catch { text = ''; }
  if (text.includes('bs-session-watch')) {
    // Point an existing entry at this install: a moved or reinstalled package leaves a dead path.
    const next = withSubagentLimit(refreshWatchEntry(text, pluginHref), maxSubagents);
    if (next !== text) writeFileSync(file, next, { mode: 0o600 });
    return;
  }
  text = withSubagentLimit(text, maxSubagents);
  const block = [
    '- insert:',
    '  - id: bs-session-watch',
    `    name: ${JSON.stringify(pluginHref)}`,
    '    config:',
    `      notice: ${JSON.stringify(join(homedir(), '.dsh', 'bs-sync-notice'))}`,
    '',
  ].join('\n');
  const trimmed = text.trim();
  const next = !trimmed || trimmed === '[]' ? block : `${text.replace(/\s*$/, '\n')}${block}`;
  writeFileSync(file, next, { mode: 0o600 });
}

/** Move sessions left under the private BS tree into the shared store. Idempotent. */
export function adoptPrivateSessions(from = join(paths.harnessHome, 'sessions'), to = sharedSessionsRoot()): number {
  if (isolatedHome() && !process.env.BS_SESSION_STORE) return 0;
  if (resolve(from) === resolve(to) || !existsSync(from)) return 0;
  mkdirSync(to, { recursive: true, mode: 0o700 });
  let n = 0;
  let projects: string[];
  try { projects = readdirSync(from); } catch { return 0; }
  for (const proj of projects) {
    if (proj.startsWith('.')) continue;
    const pdir = join(from, proj);
    let st; try { st = statSync(pdir); } catch { continue; }
    if (!st.isDirectory()) continue;
    let sessions: string[];
    try { sessions = readdirSync(pdir); } catch { continue; }
    for (const id of sessions) {
      if (id.startsWith('.')) continue;
      const src = join(pdir, id);
      let sst; try { sst = statSync(src); } catch { continue; }
      if (!sst.isDirectory()) continue;
      const dest = join(to, proj, id);
      if (existsSync(dest)) continue;
      mkdirSync(join(to, proj), { recursive: true, mode: 0o700 });
      try { renameSync(src, dest); n++; } catch { /* the other app may be reading; leave it */ }
    }
  }
  return n;
}
