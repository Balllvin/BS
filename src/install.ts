/**
 * Reproducible install of a release tarball. `npm install -g <tgz>` does not honour the
 * package's npm-shrinkwrap.json for every transitive dependency (a newly published patch of a
 * floating range can slip in), so BS never installs that way. Instead:
 *
 *   1. unpack the verified tarball into a staging dir next to the install,
 *   2. `npm ci --omit=dev --ignore-scripts` inside it: npm ci installs exactly the versions and
 *      integrity hashes in the shipped npm-shrinkwrap.json, or fails,
 *   3. the caller verifies the staged tree against the release manifest and smoke-tests it,
 *   4. activate: swap the staged dir in and point bin/bscode at it.
 *
 * Nothing replaces the current install until the new one has passed. install.sh does the same
 * steps in POSIX sh; scripts/release.mjs uses this to build the manifest, so the layout matches.
 */
import { spawnSync, execFileSync } from 'node:child_process';
import { chmodSync, existsSync, lstatSync, mkdirSync, mkdtempSync, readFileSync, renameSync, rmSync, symlinkSync, unlinkSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { topPkgDir } from './integrity.js';

/** Resolved dependency set of a shrinkwrap/lockfile: non-dev `packages` entries keyed by path. */
export function depSet(lock: any): Map<string, string> {
  const out = new Map<string, string>();
  for (const [k, v] of Object.entries((lock?.packages ?? {}) as Record<string, any>)) {
    if (!k || v?.dev === true || v?.devOptional === true) continue;
    out.set(k, `${v.version}|${v.resolved ?? ''}|${v.integrity ?? ''}`);
  }
  return out;
}

/** Same installed dependency set → an update only swaps app files, no npm run needed. */
export function depSetEqual(a: any, b: any): boolean {
  const x = depSet(a), y = depSet(b);
  if (x.size !== y.size) return false;
  for (const [k, v] of x) if (y.get(k) !== v) return false;
  return true;
}

/** Lock keys (package dirs) whose installed content differs between two shrinkwraps. */
export function changedDepDirs(oldLock: any, newLock: any): string[] {
  const x = depSet(oldLock), y = depSet(newLock);
  const out: string[] = [];
  for (const [k, v] of y) if (x.get(k) !== v) out.push(k);
  for (const k of x.keys()) if (!y.has(k)) out.push(k);
  return out;
}

/** Top-level package dirs a set of changed lock keys touches (for slim-manifest dir checks). */
export function changedTopDirs(changed: string[]): Set<string> {
  const out = new Set<string>();
  for (const k of changed) { const d = topPkgDir(k); if (d) out.add(d); }
  return out;
}

/**
 * Verify scope for an update that reused the previous node_modules: the app plus package dirs
 * whose lock entry changed. Unchanged dependency dirs are not hashed (or descended into).
 */
export function updateScope(changed: string[]): (rel: string, isDir: boolean) => boolean {
  const dirs = changed.filter((d) => d.startsWith('node_modules/'));
  return (rel, isDir) =>
    !rel.startsWith('node_modules/') ||
    dirs.some((d) => (isDir ? rel === d || rel.startsWith(d + '/') || d.startsWith(rel + '/') : rel === d || rel.startsWith(d + '/')));
}

/**
 * Copy a tree fast: APFS clonefile, then a reflink/CoW copy, then hardlinks, then a plain copy.
 * Returns how it was copied. On 'link' the clone shares inodes with the source: npm replaces
 * package dirs wholesale so only `.package-lock.json` (rewritten in place) must be unlinked —
 * the caller drops it from the clone.
 */
export function cloneTree(src: string, dst: string): 'clonefile' | 'reflink' | 'link' | 'copy' {
  const tries: [string, string[]][] = [['clonefile', ['-c', src, dst]], ['reflink', ['--reflink', '-a', src, dst]], ['link', ['-al', src, dst]], ['copy', ['-a', src, dst]]];
  for (const [how, args] of tries) {
    const r = spawnSync('cp', args, { stdio: ['ignore', 'ignore', 'pipe'] });
    if (r.status === 0) return how as 'clonefile' | 'reflink' | 'link' | 'copy';
  }
  throw new Error(`could not copy ${src}`);
}

/** npm that belongs to the running node when there is one (a private Node from install.sh), else npm on PATH. */
export function npmCommand(): { cmd: string; pre: string[] } {
  const cli = join(dirname(process.execPath), '..', 'lib', 'node_modules', 'npm', 'bin', 'npm-cli.js');
  if (existsSync(cli)) return { cmd: process.execPath, pre: [cli] };
  return { cmd: 'npm', pre: [] };
}

export const NPM_CI_ARGS = ['ci', '--omit=dev', '--ignore-scripts', '--no-audit', '--no-fund', '--no-update-notifier', '--loglevel=error'];

const NPM_DELTA_ARGS = ['install', '--omit=dev', '--ignore-scripts', '--no-audit', '--no-fund', '--no-update-notifier', '--prefer-offline', '--loglevel=error'];

const npmRun = (cmd: { cmd: string; pre: string[] }, args: string[], cwd: string, timeoutMs: number): void => {
  const r = spawnSync(cmd.cmd, [...cmd.pre, ...args], { cwd, encoding: 'utf8', timeout: timeoutMs });
  if (r.status !== 0) throw new Error(`${args[0]} failed: ${(r.stderr || r.stdout || String(r.error ?? '')).trim().split('\n').slice(-3).join(' ')}`);
};

/**
 * Unpack + install into `<prefix>/lib/node_modules/.bscode-stage-*`. Returns the staged root.
 * With `reuseModules` (an existing install to borrow node_modules from) the dependency tree is
 * cloned instead of reinstalled: `updateDeps` false skips npm entirely (identical shrinkwrap),
 * true runs `npm install` so only changed packages are fetched.
 */
export function stageTarball(tgz: string, prefix: string, opts: { timeoutMs?: number; reuseModules?: string; updateDeps?: boolean } = {}): string {
  const lib = join(prefix, 'lib', 'node_modules');
  mkdirSync(lib, { recursive: true });
  const stage = mkdtempSync(join(lib, '.bscode-stage-'));
  try {
    execFileSync('tar', ['-xzf', tgz, '-C', stage, '--strip-components=1'], { stdio: ['ignore', 'ignore', 'pipe'] });
    if (!existsSync(join(stage, 'npm-shrinkwrap.json'))) throw new Error('the package has no npm-shrinkwrap.json');
    const npm = npmCommand();
    const reuse = opts.reuseModules && existsSync(join(opts.reuseModules, 'node_modules')) ? opts.reuseModules : undefined;
    if (reuse) {
      const how = cloneTree(join(reuse, 'node_modules'), join(stage, 'node_modules'));
      if (how === 'link') try { unlinkSync(join(stage, 'node_modules', '.package-lock.json')); } catch { /* npm rewrites it */ }
      if (opts.updateDeps === true) {
        // Drop package dirs the new lock no longer resolves, then reconcile: npm install only
        // touches what the new shrinkwrap actually changed.
        let oldLock: any = {};
        try { oldLock = JSON.parse(readFileSync(join(reuse, 'npm-shrinkwrap.json'), 'utf8')); } catch { /* delta against nothing */ }
        const removed = [...depSet(oldLock).keys()].filter((k) => !depSet(JSON.parse(readFileSync(join(stage, 'npm-shrinkwrap.json'), 'utf8'))).has(k));
        for (const k of removed) rmSync(join(stage, k), { recursive: true, force: true });
        npmRun(npm, NPM_DELTA_ARGS, stage, opts.timeoutMs ?? 600000);
      }
    } else {
      npmRun(npm, NPM_CI_ARGS, stage, opts.timeoutMs ?? 600000);
    }
    try { chmodSync(join(stage, 'dist', 'cli.js'), 0o755); } catch { /* checked by the smoke test */ }
    return stage;
  } catch (e) {
    rmSync(stage, { recursive: true, force: true });
    throw e;
  }
}

/**
 * Swap the staged tree in as `<prefix>/lib/node_modules/bscode` and link `<prefix>/bin/bscode`.
 * A regular-file bin (the wrapper install.sh writes for a private Node) is left alone.
 */
export function activateStage(stage: string, prefix: string, name = 'bscode'): string {
  const lib = join(prefix, 'lib', 'node_modules');
  const dest = join(lib, name);
  const old = join(lib, `.${name}-old-${process.pid}`);
  if (existsSync(dest)) renameSync(dest, old);
  try { renameSync(stage, dest); } catch (e) { if (existsSync(old)) renameSync(old, dest); throw e; }
  rmSync(old, { recursive: true, force: true });
  const binDir = join(prefix, 'bin');
  mkdirSync(binDir, { recursive: true });
  const bin = join(binDir, name);
  let st; try { st = lstatSync(bin); } catch { st = undefined; }
  if (!st || st.isSymbolicLink()) {
    if (st) unlinkSync(bin);
    symlinkSync(join('..', 'lib', 'node_modules', name, 'dist', 'cli.js'), bin);
  }
  return dest;
}
