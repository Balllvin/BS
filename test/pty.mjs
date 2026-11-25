// Spawn one shell command in a pseudo-terminal, with the usual stdio pipes. macOS has BSD `script`, which refuses
// a piped stdin, so there the command runs through pty-run.py (forkpty). Linux uses util-linux `script`.
import { spawn, spawnSync } from 'node:child_process';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));

// Every pty this process started. Helpers do not always hang up the terminal program when a test stops them,
// so on exit each started tree is hung up (SIGHUP, as a closed terminal does) and then killed.
const started = new Set();

function descendantsOf(root) {
  const kids = new Map();
  for (const line of spawnSync('ps', ['-A', '-o', 'pid=,ppid='], { encoding: 'utf8' }).stdout.split('\n')) {
    const [pid, ppid] = line.trim().split(/\s+/).map(Number);
    if (pid && ppid !== undefined) kids.set(ppid, [...(kids.get(ppid) ?? []), pid]);
  }
  const found = [];
  for (const todo = [root]; todo.length; ) for (const k of kids.get(todo.pop()) ?? []) { found.push(k); todo.push(k); }
  return found;
}

function hangUp(pid) {
  for (const k of descendantsOf(pid)) try { process.kill(k, 'SIGHUP'); } catch { /* gone */ }
  try { process.kill(pid, 'SIGKILL'); } catch { /* gone */ }
}

process.on('exit', () => { for (const c of started) hangUp(c.pid); });

export function ptySpawn(cmd, opts) {
  const child = process.platform === 'darwin'
    ? spawn('python3', [join(here, 'pty-run.py'), cmd], opts)
    : spawn('script', ['-qfec', cmd, '/dev/null'], opts);
  started.add(child);
  child.once('exit', () => started.delete(child));
  return child;
}

/** The bscode process under a pty parent. `sh -c` sits between them, so walk down until a dist/cli.js command shows. */
export function cliPid(parent) {
  const kids = (pid) => spawnSync('pgrep', ['-P', String(pid)], { encoding: 'utf8' }).stdout.trim().split('\n').filter(Boolean).map(Number);
  const queue = [parent];
  while (queue.length) {
    for (const k of kids(queue.shift())) {
      // The pty helper and sh carry the same command line, so the executable must be node itself.
      const ps = (f) => spawnSync('ps', ['-o', f, '-p', String(k)], { encoding: 'utf8' }).stdout.trim();
      if (ps('comm=').split('/').pop() === 'node' && ps('command=').includes('dist/cli.js')) return k;
      queue.push(k);
    }
  }
  return undefined;
}
