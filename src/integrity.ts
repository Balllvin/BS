/**
 * Whole-install integrity. A release publishes `bscode-<v>.manifest.json`: the sha256 of every
 * file of the installed package tree (bscode itself plus every dependency, installed from the
 * shipped npm-shrinkwrap.json with --ignore-scripts). `update`, `install.sh`, `update --verify`
 * and `doctor` compare the installed tree with it.
 *
 * Optional packages (optional deps — platform addons for another OS, or any dep npm may skip
 * wholesale like @emnapi/runtime on some installs) are listed by package, not by file: if one is
 * missing entirely that is expected, if one is present that the manifest has not hashed (built on
 * another platform) it is reported as covered only by the shrinkwrap's npm integrity hash.
 */
import { createHash } from 'node:crypto';
import { chmodSync, existsSync, lstatSync, readdirSync, readFileSync, readlinkSync, statSync } from 'node:fs';
import { join, relative, sep } from 'node:path';

export interface Manifest {
  name: string;
  version: string;
  algorithm: 'sha256';
  platform: string;
  files: Record<string, string>;
  /** package dirs (relative) that are optional platform packages */
  optional: string[];
  /** sha256 over the sorted "hash  path" lines */
  root: string;
}

/** npm writes this itself on every install; its content depends on the install, not the release. */
const SKIP = new Set(['node_modules/.package-lock.json']);
const skipped = (rel: string) => SKIP.has(rel) || rel.startsWith('node_modules/.bin/') || rel.endsWith('/node_modules/.package-lock.json');

/**
 * Hash every file under root. `scope(rel, isDir)` limits the walk: directories where it returns
 * false are skipped entirely (contents not hashed); files/symlinks where it returns false are not
 * hashed. Used by `update` to verify only the parts of the tree that could have changed.
 */
export function hashTree(root: string, scope?: (rel: string, isDir: boolean) => boolean): Record<string, string> {
  const out: Record<string, string> = {};
  const walk = (dir: string) => {
    for (const ent of readdirSync(dir, { withFileTypes: true })) {
      const abs = join(dir, ent.name);
      const rel = relative(root, abs).split(sep).join('/');
      if (skipped(rel)) continue;
      if (ent.isDirectory()) { if (!scope || scope(rel, true)) walk(abs); continue; }
      if (scope && !scope(rel, false)) continue;
      if (ent.isSymbolicLink()) { out[rel] = 'link:' + readlinkSync(abs); continue; }
      if (ent.isFile()) out[rel] = createHash('sha256').update(readFileSync(abs)).digest('hex');
    }
  };
  walk(root);
  return out;
}

export function rootHash(files: Record<string, string>): string {
  const lines = Object.keys(files).sort().map((k) => `${files[k]}  ${k}`).join('\n');
  return createHash('sha256').update(lines).digest('hex');
}

/** Optional package dirs from a shrinkwrap/lockfile (`packages` keys): any dep npm may skip. */
export function optionalPlatformDirs(lock: any): string[] {
  return Object.entries(lock?.packages ?? {})
    .filter(([k, v]: [string, any]) => k && v?.optional)
    .map(([k]) => k);
}

export function buildManifest(root: string, lock: any): Manifest {
  const pkg = JSON.parse(readFileSync(join(root, 'package.json'), 'utf8'));
  const files = hashTree(root);
  return { name: pkg.name, version: pkg.version, algorithm: 'sha256', platform: `${process.platform}-${process.arch}`, files, optional: optionalPlatformDirs(lock), root: rootHash(files) };
}

export interface VerifyResult {
  ok: boolean;
  checked: number;
  mismatched: string[];
  missing: string[];
  extra: string[];
  /** platform packages present but not hashed by this manifest (built on another platform) */
  unhashedPlatform: string[];
}

const pkgDirOf = (rel: string, optional: string[]) => optional.find((d) => rel === d || rel.startsWith(d + '/'));

export function verifyTree(root: string, m: Manifest, scope?: (rel: string, isDir: boolean) => boolean): VerifyResult {
  const have = hashTree(root, scope);
  const mismatched: string[] = [], missing: string[] = [], extra: string[] = [];
  const unhashed = new Set<string>();
  const presentOptional = new Set<string>();
  for (const rel of Object.keys(have)) { const d = pkgDirOf(rel, m.optional); if (d) presentOptional.add(d); }
  const manifestOptional = new Set<string>();
  for (const rel of Object.keys(m.files)) { const d = pkgDirOf(rel, m.optional); if (d) manifestOptional.add(d); }
  let checked = 0;
  for (const [rel, want] of Object.entries(m.files)) {
    if (scope && !scope(rel, false)) continue;
    const got = have[rel];
    if (got === undefined) {
      const d = pkgDirOf(rel, m.optional);
      if (d && !presentOptional.has(d)) continue; // platform package for another OS: not installed here
      missing.push(rel); continue;
    }
    checked++;
    if (got !== want) mismatched.push(rel);
  }
  for (const rel of Object.keys(have)) {
    if (rel in m.files) continue;
    const d = pkgDirOf(rel, m.optional);
    if (d && !manifestOptional.has(d)) { unhashed.add(d); continue; }
    extra.push(rel);
  }
  return { ok: !mismatched.length && !missing.length && !extra.length, checked, mismatched, missing, extra, unhashedPlatform: [...unhashed] };
}

/**
 * Slim manifest (`bscode-<v>.manifest.slim.json`, ~1% of the full manifest): app files hashed
 * individually, each top-level dependency dir by one aggregate hash. `update` and `install.sh`
 * download this instead of the full manifest; the full manifest stays for `update --verify`.
 */
export interface SlimManifest {
  name: string;
  version: string;
  algorithm: 'sha256';
  platform: string;
  files: Record<string, string>;
  /** top-level package dir -> aggregate sha256 of its file hashes */
  dirs: Record<string, string>;
  optional: string[];
  root: string;
}

/** The top-level package dir a path under node_modules belongs to (`@a/b` counts the scope). */
export const topPkgDir = (rel: string): string | undefined => {
  const p = rel.split('/');
  if (p[0] !== 'node_modules' || p.length < 2) return undefined;
  return p[1].startsWith('@') ? (p.length > 2 ? `${p[0]}/${p[1]}/${p[2]}` : undefined) : `${p[0]}/${p[1]}`;
};

/** Aggregate hash of one package dir from a full file map: sha256 over sorted "hash  path" lines. */
export function dirHash(files: Record<string, string>, dir: string): string {
  const sub: Record<string, string> = {};
  const pre = dir + '/';
  for (const [k, v] of Object.entries(files)) if (k.startsWith(pre)) sub[k.slice(pre.length)] = v;
  return rootHash(sub);
}

/** A full manifest folded into the slim form (the verify of a dir rehashes it on disk). */
export function slimify(m: Manifest): SlimManifest {
  const files: Record<string, string> = {};
  const dirs: Record<string, string> = {};
  for (const rel of Object.keys(m.files)) {
    const d = topPkgDir(rel);
    if (d) dirs[d] = ''; else files[rel] = m.files[rel];
  }
  for (const d of Object.keys(dirs)) dirs[d] = dirHash(m.files, d);
  return { name: m.name, version: m.version, algorithm: 'sha256', platform: m.platform, files, dirs, optional: m.optional, root: rootHash({ ...files, ...dirs }) };
}

/** Hash the files of one package dir on disk (dir-relative keys, same walk rules as the manifest). */
export function hashDirTree(root: string, dir: string): Record<string, string> {
  const scoped = hashTree(root, (rel) => rel === dir || rel.startsWith(dir + '/') || dir.startsWith(rel + '/'));
  const out: Record<string, string> = {};
  for (const [k, v] of Object.entries(scoped)) out[k.slice(dir.length + 1)] = v;
  return out;
}

/**
 * Verify against a slim manifest: every app file by hash, every package dir by presence, and —
 * when `dirs` is given — only the dirs in that set by content. Pass no `dirs` to hash every dir
 * (a fresh install); pass the changed dirs to keep an update under a second.
 */
export function verifySlim(root: string, m: SlimManifest, dirs?: Set<string>): VerifyResult {
  const mismatched: string[] = [], missing: string[] = [];
  let checked = 0;
  for (const [rel, want] of Object.entries(m.files)) {
    const abs = join(root, rel);
    let got: string | undefined;
    try {
      const st = lstatSync(abs);
      if (st.isSymbolicLink()) got = 'link:' + readlinkSync(abs);
      else if (st.isFile()) got = createHash('sha256').update(readFileSync(abs)).digest('hex');
    } catch { /* missing */ }
    if (got === undefined) { missing.push(rel); continue; }
    checked++;
    if (got !== want) mismatched.push(rel);
  }
  for (const [dir, want] of Object.entries(m.dirs)) {
    if (!existsSync(join(root, dir))) {
      if (!m.optional.includes(dir)) missing.push(dir + '/');
      continue;
    }
    if (dirs && !dirs.has(dir)) continue;
    checked++;
    if (rootHash(hashDirTree(root, dir)) !== want) mismatched.push(dir + '/');
  }
  return { ok: !mismatched.length && !missing.length, checked, mismatched, missing, extra: [], unhashedPlatform: [] };
}

export function summarizeVerify(r: VerifyResult): string {
  const parts = [`${r.checked - r.mismatched.length} files match`];
  if (r.mismatched.length) parts.push(`${r.mismatched.length} changed (${r.mismatched.slice(0, 3).join(', ')}${r.mismatched.length > 3 ? ', …' : ''})`);
  if (r.missing.length) parts.push(`${r.missing.length} missing (${r.missing.slice(0, 3).join(', ')}${r.missing.length > 3 ? ', …' : ''})`);
  if (r.extra.length) parts.push(`${r.extra.length} not in the manifest (${r.extra.slice(0, 3).join(', ')}${r.extra.length > 3 ? ', …' : ''})`);
  if (r.unhashedPlatform.length) parts.push(`${r.unhashedPlatform.length} optional package(s) covered by the shrinkwrap integrity only`);
  return parts.join(' · ');
}

/**
 * Installs run with --ignore-scripts. The one thing a skipped dependency script did that matters
 * is restoring the executable bit on node-pty's macOS spawn-helper; do it here (mode only, the
 * content is still checked against the manifest).
 */
export function fixNativeHelpers(root: string): string[] {
  const fixed: string[] = [];
  const pty = join(root, 'node_modules', 'node-pty');
  for (const p of [join(pty, 'prebuilds', `${process.platform}-${process.arch}`, 'spawn-helper'), join(pty, 'build', 'Release', 'spawn-helper')]) {
    try {
      if (existsSync(p) && lstatSync(p).isFile() && (statSync(p).mode & 0o111) === 0) { chmodSync(p, 0o755); fixed.push(p); }
    } catch { /* best effort */ }
  }
  return fixed;
}
