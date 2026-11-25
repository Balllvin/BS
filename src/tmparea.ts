import { lstatSync, mkdirSync, readdirSync, rmdirSync, rmSync, statSync, unlinkSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

/**
 * BS's temp area: <os tmp>/bscode-<uid>, ours alone (mode 0700, owned by this user, not a symlink).
 *
 * The agent backend saves long tool output ("spill" files) under a root folder. Left to itself it
 * makes a fresh dsh-spill-XXXXXX folder in the OS temp dir on every start and never removes it,
 * so every bscode start left one behind. BS gives it one fixed root instead, <area>/spill, shared
 * by all BS runs (the backend supports a shared root: files go into per-session folders). BS keeps
 * the backend's own startup sweep off, because that sweep also deletes other processes' empty
 * dsh-spill-* folders, which may belong to a run that is still going; BS ages out its own root
 * instead (sweepSpillRoot): only files older than SPILL_DAYS and then-empty session folders.
 */
export const SPILL_DAYS = 30;

function uid(): string { return typeof process.getuid === 'function' ? String(process.getuid()) : 'user'; }

/** Path of the BS temp area (not created). */
export function tmpAreaPath(): string { return join(tmpdir(), `bscode-${uid()}`); }

function privateDir(dir: string): boolean {
  try { mkdirSync(dir, { mode: 0o700 }); } catch (e) { if ((e as NodeJS.ErrnoException).code !== 'EEXIST') return false; }
  try {
    const st = lstatSync(dir);
    if (!st.isDirectory() || st.isSymbolicLink()) return false;
    if (typeof process.getuid === 'function' && st.uid !== process.getuid()) return false;
    if (process.platform !== 'win32' && (st.mode & 0o077) !== 0) return false;
  } catch { return false; }
  return true;
}

/** The backend's spill root, created if needed; undefined when the temp area is not safe to use (the backend then keeps its default). */
export function spillRoot(): string | undefined {
  const area = tmpAreaPath();
  if (!privateDir(area)) return undefined;
  const root = join(area, 'spill');
  return privateDir(root) ? root : undefined;
}

/** Delete spill files older than `days` and session folders left empty; never anything else. Returns what it removed. */
export function sweepSpillRoot(root: string, days = SPILL_DAYS, now = Date.now()): string[] {
  const removed: string[] = [];
  const cutoff = now - days * 86_400_000;
  let sessions: string[] = [];
  try { sessions = readdirSync(root); } catch { return removed; }
  for (const s of sessions) {
    if (!/^session-[0-9a-f]{12}$/.test(s)) continue;
    const dir = join(root, s);
    try { if (!lstatSync(dir).isDirectory()) continue; } catch { continue; }
    let files: string[] = [];
    try { files = readdirSync(dir); } catch { continue; }
    for (const f of files) {
      const p = join(dir, f);
      try { const st = lstatSync(p); if (st.isFile() && st.mtimeMs < cutoff) { unlinkSync(p); removed.push(p); } } catch { /* raced */ }
    }
    // A live run writing into it recreates the folder; rmdir only ever removes an empty one.
    try { if (readdirSync(dir).length === 0 && statSync(dir).mtimeMs < cutoff) { rmdirSync(dir); removed.push(dir); } } catch { /* not empty or raced */ }
  }
  return removed;
}

/**
 * The backend's temp folder for this BS process: <area>/run/<pid>, given to it as TMPDIR. The backend makes a
 * dsh-subprocess-* folder there per command and removes it when it exits cleanly; a run killed hard (a closed
 * terminal, SIGKILL) left them in the OS temp dir for good. Here they are found again: sweepRunTmp removes the
 * dsh-* folders of runs whose process is gone, and this process removes its own at exit.
 */
export function runTmp(pid = process.pid): string | undefined {
  const area = tmpAreaPath();
  if (!privateDir(area)) return undefined;
  const run = join(area, 'run');
  if (!privateDir(run)) return undefined;
  const dir = join(run, String(pid));
  return privateDir(dir) ? dir : undefined;
}

function alive(pid: number): boolean {
  try { process.kill(pid, 0); return true; } catch (e) { return (e as NodeJS.ErrnoException).code === 'EPERM'; }
}

/** Remove the backend's dsh-* folders (and nothing else) from a run folder, then the folder itself if it is empty. */
export function clearRunTmp(dir: string): string[] {
  const removed: string[] = [];
  let names: string[] = [];
  try { names = readdirSync(dir); } catch { return removed; }
  for (const n of names) {
    if (!n.startsWith('dsh-')) continue;
    try { rmSync(join(dir, n), { recursive: true, force: true, maxRetries: 3, retryDelay: 50 }); removed.push(join(dir, n)); } catch { /* busy */ }
  }
  try { if (readdirSync(dir).length === 0) rmdirSync(dir); } catch { /* not empty or gone */ }
  return removed;
}

/** The run folders of BS processes that are gone: their backend's leftovers. Never touches a live run. */
export function sweepRunTmp(): string[] {
  const run = join(tmpAreaPath(), 'run');
  let pids: string[] = [];
  try { pids = readdirSync(run); } catch { return []; }
  const removed: string[] = [];
  for (const p of pids) if (/^\d+$/.test(p) && Number(p) !== process.pid && !alive(Number(p))) removed.push(...clearRunTmp(join(run, p)));
  return removed;
}
