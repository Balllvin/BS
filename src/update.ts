/**
 * `bscode update`: version check against the GitHub releases of the BS repo, checksum-verified
 * download, a staged reproducible install (npm ci from the shipped shrinkwrap) that is verified
 * and smoke-tested before it replaces the current one, changelog, and a cached
 * once-a-day "update available" notice on launch.
 *
 * Network: only api.github.com / github.com (and its release-asset CDN) for the check and
 * download, plus the npm registry for dependencies during install. Nothing else.
 */
import { execFile, execFileSync, spawnSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { existsSync, mkdirSync, mkdtempSync, readFileSync, rmSync, writeFileSync } from 'node:fs';
import { homedir, tmpdir } from 'node:os';
import { basename, dirname, join, resolve, sep } from 'node:path';
import { COMMAND, NAME, PACKAGE_ROOT, VERSION } from './brand.js';
import { paths, writeJson, type BsConfig } from './config.js';
import { fixNativeHelpers, summarizeVerify, verifySlim, verifyTree, type Manifest, type SlimManifest } from './integrity.js';
import { activateStage, changedDepDirs, changedTopDirs, depSetEqual, stageTarball, updateScope } from './install.js';

export const UPDATE_REPO = () => process.env.BSCODE_UPDATE_REPO || 'Balllvin/BS';
export const CHECK_TTL_MS = 24 * 60 * 60 * 1000;
export const NOTICE_TTL_MS = 24 * 60 * 60 * 1000;
export type Channel = 'stable' | 'beta';

export interface ReleaseAsset { name: string; apiUrl: string; downloadUrl: string; size: number }
export interface Release { tag: string; version: string; prerelease: boolean; draft: boolean; notes: string; published: string; assets: ReleaseAsset[] }
export interface UpdateStatus {
  current_version: string; latest_version?: string; update_available: boolean; channel: Channel;
  installer: Installer; repo: string; via?: string; checked_at?: string; error?: string; notice_enabled: boolean;
}
export type Installer = 'npm-prefix' | 'git-checkout' | 'unknown';

// ---------- versions ----------
export function parseVersion(v: string): { nums: number[]; pre: string[] } | undefined {
  const m = /^v?(\d+)\.(\d+)\.(\d+)(?:-([0-9A-Za-z.-]+))?(?:\+.*)?$/.exec(v.trim());
  if (!m) return undefined;
  return { nums: [Number(m[1]), Number(m[2]), Number(m[3])], pre: m[4] ? m[4].split('.') : [] };
}
/** Semver precedence: -1, 0, 1. Unparseable versions sort lowest. */
export function compareVersions(a: string, b: string): number {
  const x = parseVersion(a), y = parseVersion(b);
  if (!x || !y) return x ? 1 : y ? -1 : 0;
  for (let i = 0; i < 3; i++) if (x.nums[i] !== y.nums[i]) return x.nums[i] < y.nums[i] ? -1 : 1;
  if (!x.pre.length || !y.pre.length) return x.pre.length === y.pre.length ? 0 : x.pre.length ? -1 : 1;
  for (let i = 0; i < Math.max(x.pre.length, y.pre.length); i++) {
    const p = x.pre[i], q = y.pre[i];
    if (p === undefined) return -1;
    if (q === undefined) return 1;
    const pn = /^\d+$/.test(p), qn = /^\d+$/.test(q);
    if (pn && qn && Number(p) !== Number(q)) return Number(p) < Number(q) ? -1 : 1;
    if (pn !== qn) return pn ? -1 : 1;
    if (p !== q) return p < q ? -1 : 1;
  }
  return 0;
}
export function pickLatest(releases: Release[], channel: Channel): Release | undefined {
  return releases
    .filter((r) => !r.draft && parseVersion(r.version) && (channel === 'beta' || (!r.prerelease && !parseVersion(r.version)!.pre.length)))
    .sort((a, b) => compareVersions(b.version, a.version))[0];
}

// ---------- settings ----------
export function updateNoticeEnabled(cfg: Pick<BsConfig, 'updateCheck'>, env: NodeJS.ProcessEnv = process.env): boolean {
  if (cfg.updateCheck === false) return false;
  for (const k of ['BSCODE_NO_UPDATE_CHECK', 'BS_NO_UPDATE_CHECK']) if (env[k] && env[k] !== '0' && env[k] !== 'false') return false;
  if (env.CI) return false;
  return true;
}
export function channelOf(cfg: Pick<BsConfig, 'updateChannel'>, env: NodeJS.ProcessEnv = process.env): Channel {
  const c = env.BSCODE_UPDATE_CHANNEL || cfg.updateChannel;
  return c === 'beta' ? 'beta' : 'stable';
}

// ---------- fetching ----------
function ghToken(): string | undefined { return process.env.GITHUB_TOKEN || process.env.GH_TOKEN || undefined; }
/** `gh` output without blocking the event loop (the startup check runs while the TUI paints). */
function ghAsync(args: string[], timeoutMs: number): Promise<string> {
  return new Promise((res, rej) => {
    execFile('gh', args, { timeout: timeoutMs, maxBuffer: 16 << 20 }, (err, stdout, stderr) => {
      if (err) { Object.assign(err, { stderr }); rej(err); } else res(String(stdout));
    });
  });
}

function toRelease(r: any): Release {
  return {
    tag: String(r.tag_name), version: String(r.tag_name).replace(/^v/, ''), prerelease: !!r.prerelease, draft: !!r.draft,
    notes: String(r.body ?? ''), published: String(r.published_at ?? ''),
    assets: (r.assets ?? []).map((a: any) => ({ name: String(a.name), apiUrl: String(a.url), downloadUrl: String(a.browser_download_url), size: Number(a.size) || 0 })),
  };
}

/** Releases newest-first. Tries GITHUB_TOKEN/GH_TOKEN, then the gh CLI's own login, then anonymous (public repos). */
export async function fetchReleases(timeoutMs = 8000): Promise<{ releases: Release[]; via: string }> {
  const repo = UPDATE_REPO();
  if (!/^[\w.-]+\/[\w.-]+$/.test(repo)) throw new Error(`bad update repo: ${repo}`);
  const url = `https://api.github.com/repos/${repo}/releases?per_page=30`;
  const errors: string[] = [];
  const token = ghToken();
  if (token) {
    try { return { releases: await getJson(url, timeoutMs, token), via: 'token' }; } catch (e) { errors.push(`token: ${(e as Error).message}`); }
  }
  try {
    const out = await ghAsync(['api', `repos/${repo}/releases?per_page=30`], timeoutMs);
    return { releases: (JSON.parse(out) as any[]).map(toRelease), via: 'gh' };
  } catch (e) {
    // No gh installed: skip it quietly, as before.
    if ((e as NodeJS.ErrnoException).code !== 'ENOENT') errors.push(`gh: ${String((e as any).stderr || (e as Error).message).trim().split('\n')[0]}`);
  }
  try { return { releases: await getJson(url, timeoutMs), via: 'anonymous' }; } catch (e) { errors.push(`anonymous: ${(e as Error).message}`); }
  throw new Error(`could not read releases of ${repo} (${errors.join('; ')}). Check your network or run \`gh auth login\` / set GITHUB_TOKEN.`);
}
async function getJson(url: string, timeoutMs: number, token?: string): Promise<Release[]> {
  const res = await fetch(url, { headers: { accept: 'application/vnd.github+json', 'user-agent': `${COMMAND}/${VERSION}`, ...(token ? { authorization: `Bearer ${token}` } : {}) }, signal: AbortSignal.timeout(timeoutMs) });
  if (!res.ok) throw new Error(`HTTP ${res.status}`);
  return ((await res.json()) as any[]).map(toRelease);
}

// ---------- status + cache ----------
interface CacheFile { checked_at: number; channel: Channel; latest_version?: string; via?: string; notified_at?: number; notified_version?: string }
function readCache(): CacheFile | undefined { try { return JSON.parse(readFileSync(paths.updateCheck, 'utf8')); } catch { return undefined; } }
function writeCache(c: CacheFile): void { try { mkdirSync(dirname(paths.updateCheck), { recursive: true, mode: 0o700 }); writeJson(paths.updateCheck, c); } catch { /* best effort */ } }

/**
 * The clean-reinstall path. install.sh stages the release next to the install, runs `npm ci` from
 * the shipped shrinkwrap, verifies every file against the manifest and only then swaps it in, so
 * it repairs any tree, including one left by the in-place `npm install -g` updater of 0.2.6 and
 * older (that npm call ignores the shrinkwrap, so its tree never matches a newer manifest).
 */
export function reinstallHint(tag = 'latest', root = PACKAGE_ROOT): string {
  const prefix = installer(root) === 'npm-prefix' ? resolve(root, '..', '..', '..') : join(homedir(), '.local');
  const env = prefix === join(homedir(), '.local') ? '' : `BSCODE_PREFIX=${prefix} `;
  const ver = tag === 'latest' ? '' : `BSCODE_VERSION=${tag.replace(/^v/, '')} `;
  const dl = tag === 'latest' ? 'latest/download' : `download/${tag}`;
  return [
    `Reinstall cleanly with install.sh (same prefix; keys, config and sessions in ${paths.home.replace(homedir(), '~')} are kept):`,
    `  curl -fsSL https://github.com/${UPDATE_REPO()}/releases/${dl}/install.sh | ${ver}${env}sh`,
    `  or via gh: gh release download ${tag === 'latest' ? '' : `${tag} `}-R ${UPDATE_REPO()} -p install.sh -D /tmp/bscode-install --clobber && ${ver}${env}sh /tmp/bscode-install/install.sh`,
  ].join('\n');
}

export function installer(root = PACKAGE_ROOT): Installer {
  if (existsSync(join(root, '.git'))) return 'git-checkout';
  if (root.split(sep).slice(-2).join('/') === 'node_modules/bscode') return 'npm-prefix';
  return 'unknown';
}

export async function checkStatus(cfg: BsConfig, channel = channelOf(cfg)): Promise<UpdateStatus> {
  const base = { current_version: VERSION, channel, installer: installer(), repo: UPDATE_REPO(), notice_enabled: updateNoticeEnabled(cfg) };
  try {
    const { releases, via } = await fetchReleases();
    const latest = pickLatest(releases, channel);
    const prev = readCache();
    writeCache({ ...(prev ?? {}), checked_at: Date.now(), channel, latest_version: latest?.version, via });
    return { ...base, latest_version: latest?.version, update_available: !!latest && compareVersions(latest.version, VERSION) > 0, via, checked_at: new Date().toISOString() };
  } catch (e) {
    return { ...base, update_available: false, error: (e as Error).message };
  }
}

/**
 * The launch notice: at most one network check per day (cached), at most one notice per day,
 * never blocks startup, silent on any error. Returns the line to show, or undefined.
 */
export async function startupNotice(cfg: BsConfig, now = Date.now()): Promise<string | undefined> {
  if (!updateNoticeEnabled(cfg)) return undefined;
  const channel = channelOf(cfg);
  let cache = readCache();
  if (!cache || cache.channel !== channel || now - cache.checked_at > CHECK_TTL_MS) {
    try {
      const { releases, via } = await fetchReleases(4000);
      cache = { ...(cache ?? {}), checked_at: now, channel, latest_version: pickLatest(releases, channel)?.version, via };
      writeCache(cache);
    } catch {
      writeCache({ ...(cache ?? {}), checked_at: now, channel });
      return undefined;
    }
  }
  const latest = cache.latest_version;
  if (!latest || compareVersions(latest, VERSION) <= 0) return undefined;
  if (cache.notified_at && now - cache.notified_at < NOTICE_TTL_MS && cache.notified_version === latest) return undefined;
  writeCache({ ...cache, notified_at: now, notified_version: latest });
  return `${NAME} ${latest} is available (you have ${VERSION}) · run \`${COMMAND} update\``;
}

// ---------- download + verify ----------
export function sha256File(file: string): string { return createHash('sha256').update(readFileSync(file)).digest('hex'); }
export function parseSums(text: string): Map<string, string> {
  const m = new Map<string, string>();
  for (const line of text.split('\n')) { const r = /^([a-f0-9]{64})\s+\*?(.+)$/.exec(line.trim()); if (r) m.set(r[2].trim(), r[1]); }
  return m;
}

async function downloadAsset(rel: Release, name: string, dir: string, via: string, onBytes?: (n: number) => void): Promise<string> {
  const asset = rel.assets.find((a) => a.name === name);
  if (!asset) throw new Error(`release ${rel.tag} has no asset ${name}`);
  const dest = join(dir, basename(name));
  if (via === 'gh') {
    execFileSync('gh', ['release', 'download', rel.tag, '-R', UPDATE_REPO(), '-p', name, '-D', dir, '--clobber'], { stdio: ['ignore', 'ignore', 'pipe'], timeout: 120000 });
    onBytes?.(asset.size);
    return dest;
  }
  const token = via === 'token' ? ghToken() : undefined;
  const res = await fetch(token ? asset.apiUrl : asset.downloadUrl, {
    headers: { accept: 'application/octet-stream', 'user-agent': `${COMMAND}/${VERSION}`, ...(token ? { authorization: `Bearer ${token}` } : {}) },
    signal: AbortSignal.timeout(120000),
  });
  if (!res.ok) throw new Error(`download ${name}: HTTP ${res.status}`);
  if (!res.body) { writeFileSync(dest, Buffer.from(await res.arrayBuffer())); onBytes?.(asset.size); return dest; }
  const reader = res.body.getReader();
  const chunks: Uint8Array[] = [];
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value); onBytes?.(value.length);
  }
  writeFileSync(dest, Buffer.concat(chunks.map((c) => Buffer.from(c))));
  return dest;
}

/**
 * One-line spinner + bar on a TTY: `⠿ bscode 0.2.59 → 0.2.60 [████░░░░] 42% · phase · ~4s left`.
 * Silent when stdout is not a terminal; `clear()` erases the line before a plain log line.
 */
export class Progress {
  private static FRAMES = '⠋⠙⠹⠸⠼⠴⠦⠧⠇⠏';
  private t0 = Date.now();
  private last = '';
  private frame = 0;
  constructor(private tty: boolean, private title = '') {}
  render(frac: number, label: string, detail = ''): void {
    if (!this.tty) return;
    const g = Math.min(1, Math.max(0, frac));
    const W = 20;
    const bar = '█'.repeat(Math.round(g * W)) + '░'.repeat(W - Math.round(g * W));
    const pct = `${Math.floor(g * 100)}%`.padStart(4);
    const el = (Date.now() - this.t0) / 1000;
    const eta = g > 0.03 ? `~${Math.ceil((el * (1 - g)) / g)}s left` : '…';
    const spin = Progress.FRAMES[this.frame++ % Progress.FRAMES.length];
    const line = `${spin} ${this.title} [${bar}] ${pct} · ${label}${detail ? ` · ${detail}` : ''} · ${eta}`;
    if (line !== this.last) { this.last = line; process.stdout.write('\x1b[2K\r' + line); }
  }
  clear(): void { if (this.tty) { process.stdout.write('\x1b[2K\r'); this.last = ''; } }
  /** Seconds since construction, for the "done in Ns" line. */
  elapsed(): number { return (Date.now() - this.t0) / 1000; }
}

/** Split a release body into its notes and its `### Integrity` block (asset hashes of that release). Pure. */
export function splitIntegrity(notes: string): { notes: string; integrity: string } {
  const m = /^###\s+Integrity\b[^\n]*\n[\s\S]*?(?=^#{1,3}\s|(?![\s\S]))/m.exec(notes);
  if (!m) return { notes: notes.trim(), integrity: '' };
  return { notes: (notes.slice(0, m.index) + notes.slice(m.index + m[0].length)).trim(), integrity: m[0].replace(/^###\s+Integrity\b[^\n]*\n/, '').trim() };
}

/**
 * Notes of every release after `from` up to `to`, newest first. Each release's own Integrity block
 * names that release's tarball and manifest, so only the installed (`to`) release's block is shown,
 * once, at the end: a jump over several versions never ends on an older version's asset hashes.
 */
export function changelogBetween(releases: Release[], from: string, to: string): string {
  const picked = releases
    .filter((r) => !r.draft && compareVersions(r.version, from) > 0 && compareVersions(r.version, to) <= 0)
    .sort((a, b) => compareVersions(b.version, a.version));
  const body = picked
    .map((r) => `## ${r.tag}${r.published ? ` (${r.published.slice(0, 10)})` : ''}\n${splitIntegrity(r.notes).notes || '(no notes)'}`)
    .join('\n\n');
  const target = picked.find((r) => compareVersions(r.version, to) === 0);
  const integrity = target ? splitIntegrity(target.notes).integrity : '';
  return body && integrity ? `${body}\n\n### Integrity of the installed ${target!.tag}\n\n${integrity}` : body;
}

export interface UpdateOptions { check?: boolean; json?: boolean; force?: boolean; version?: string; channel?: Channel; log?: (s: string) => void }

/** Run `bscode update`. Returns the process exit code. */
export async function runUpdate(cfg: BsConfig, opts: UpdateOptions): Promise<number> {
  const log = opts.log ?? ((s: string) => process.stdout.write(s + '\n'));
  const channel = opts.channel ?? channelOf(cfg);
  if (opts.check) {
    const st = await checkStatus(cfg, channel);
    if (opts.json) { log(JSON.stringify(st, null, 2)); return st.error ? 1 : 0; }
    if (st.error) { log(`${NAME} v${st.current_version} [${channel}]\nUpdate check failed: ${st.error}`); return 1; }
    if (st.update_available) log(`A new version of ${NAME} is available: ${st.current_version} -> ${st.latest_version} [${channel}]\nRun \`${COMMAND} update\` to install it.`);
    else log(`${NAME} v${st.current_version} (latest: ${st.latest_version ?? 'none published'}) [${channel}] · up to date`);
    return 0;
  }

  const { releases, via } = await fetchReleases();
  const target = opts.version ? releases.find((r) => r.version === opts.version!.replace(/^v/, '')) : pickLatest(releases, channel);
  if (!target) { log(opts.version ? `No release ${opts.version} in ${UPDATE_REPO()}.` : `No ${channel} release published in ${UPDATE_REPO()}.`); return 1; }
  const cmp = compareVersions(target.version, VERSION);
  if (cmp <= 0 && !opts.force && !opts.version) { log(`Already up to date (${VERSION}, latest ${channel}: ${target.version}).`); return 0; }

  const inst = installer();
  if (inst === 'git-checkout') {
    log(`This copy runs from a git checkout (${PACKAGE_ROOT}). Update it with:\n  git -C ${PACKAGE_ROOT} fetch --tags && git -C ${PACKAGE_ROOT} checkout ${target.tag} && (cd ${PACKAGE_ROOT} && npm ci --ignore-scripts && npm run build)`);
    printChangelog(log, releases, VERSION, target.version);
    return 0;
  }
  if (inst === 'unknown') {
    log(`Cannot update in place: ${PACKAGE_ROOT} is not an npm --prefix install. Reinstall with install.sh from release ${target.tag}.`);
    return 1;
  }

  const prefix = resolve(PACKAGE_ROOT, '..', '..', '..');
  const tgzName = `bscode-${target.version}.tgz`;
  const work = mkdtempSync(join(tmpdir(), 'bscode-update-'));
  const tty = !opts.json && !!process.stdout.isTTY;
  const prog = new Progress(tty, `${NAME} ${VERSION} → ${target.version}`);
  if (!tty) log(`updating ${NAME} ${VERSION} → ${target.version}`);
  try {
    // Downloads drive 0→60%: SHA256SUMS, the tarball and the slim manifest, fetched together.
    // The slim manifest (~1% of the full one's size) is what makes the download fast; old
    // releases only have the full manifest, older ones none at all.
    const slimName = slimManifestName(target.version);
    const mName = target.assets.some((a) => a.name === slimName) ? slimName : target.assets.some((a) => a.name === manifestName(target.version)) ? manifestName(target.version) : undefined;
    const names = ['SHA256SUMS', tgzName, ...(mName ? [mName] : [])];
    const total = names.reduce((s, n) => s + Math.max(1, target.assets.find((a) => a.name === n)?.size ?? 1), 0);
    let got = 0;
    const tick = (n: number) => { got += n; prog.render(0.6 * Math.min(1, got / total), 'downloading', `${(got / 1e6).toFixed(1)}/${(total / 1e6).toFixed(1)} MB`); };
    const files = await Promise.all(names.map((n) => downloadAsset(target, n, work, via, tick)));
    const byName = new Map(names.map((n, i) => [n, files[i]]));
    const sums = parseSums(readFileSync(byName.get('SHA256SUMS')!, 'utf8'));
    for (const [n, f] of byName) {
      if (n === 'SHA256SUMS') continue;
      const want = sums.get(n);
      if (!want) throw new Error(`SHA256SUMS has no entry for ${n}`);
      const sum = sha256File(f);
      if (want !== sum) throw new Error(`checksum mismatch for ${n}: expected ${want}, got ${sum}`);
    }
    const tgz = byName.get(tgzName)!;
    // The package inside must be what the release says it is.
    const meta = JSON.parse(execFileSync('tar', ['-xzOf', tgz, 'package/package.json']).toString());
    if (meta.name !== 'bscode' || meta.version !== target.version) throw new Error(`tarball holds ${meta.name}@${meta.version}, expected bscode@${target.version}`);
    const mFile = mName ? byName.get(mName)! : undefined;
    const slim: SlimManifest | undefined = mFile && mName === slimName ? JSON.parse(readFileSync(mFile, 'utf8')) : undefined;
    const manifest: Manifest | undefined = mFile && mName !== slimName ? JSON.parse(readFileSync(mFile, 'utf8')) : undefined;
    if ((slim ?? manifest) && (slim ?? manifest)!.version !== target.version) throw new Error(`${mName} is for version ${(slim ?? manifest)!.version}`);

    // Stage next to the install. The dependency tree is cloned from the running install; npm only
    // runs when the new shrinkwrap actually resolves a different set (usual update: no npm at all).
    const newLock = JSON.parse(execFileSync('tar', ['-xzOf', tgz, 'package/npm-shrinkwrap.json']).toString());
    let oldLock: any;
    try { oldLock = JSON.parse(readFileSync(join(PACKAGE_ROOT, 'npm-shrinkwrap.json'), 'utf8')); } catch { oldLock = undefined; }
    const sameDeps = !!oldLock && depSetEqual(oldLock, newLock);
    const changed = oldLock ? changedDepDirs(oldLock, newLock) : [];
    const reuse = existsSync(join(PACKAGE_ROOT, 'node_modules')) ? PACKAGE_ROOT : undefined;
    const t0 = Date.now();
    const stageNote = !reuse ? 'installing dependencies' : sameDeps ? 'reusing dependencies' : 'updating dependencies';
    const ticker = setInterval(() => prog.render(0.6 + 0.28 * Math.min(1, (Date.now() - t0) / 10000), 'staging', stageNote), 90);
    let stage = '';
    let why = '';
    try { stage = stageTarball(tgz, prefix, { reuseModules: reuse, updateDeps: !sameDeps }); } catch (e) { why = (e as Error).message; }
    clearInterval(ticker);
    if (!why) fixNativeHelpers(stage);
    if (!why && (slim ?? manifest)) {
      // Only hash what could differ: the app files and the changed package dirs.
      prog.render(0.9, 'verifying');
      if (slim) {
        const v = verifySlim(stage, slim, reuse && oldLock ? changedTopDirs(changed) : undefined);
        if (!v.ok) why = `installed files do not match the release manifest: ${summarizeVerify(v)}`;
      } else {
        const scope = reuse && oldLock ? updateScope(changed) : undefined;
        const v = verifyTree(stage, manifest!, scope);
        if (!v.ok) {
          const full = scope ? verifyTree(stage, manifest!) : v;
          why = `installed files do not match the release manifest: ${summarizeVerify(full)}`;
        }
      }
    }
    const smoke = !why ? spawnSync(process.execPath, [join(stage, 'dist', 'cli.js'), '--version'], { encoding: 'utf8', timeout: 30000, env: { ...process.env, BSCODE_NO_UPDATE_CHECK: '1' } }) : undefined;
    if (!why && (!smoke || smoke.status !== 0 || !smoke.stdout.includes(target.version))) why = `smoke test failed: ${(smoke?.stderr || smoke?.stdout || '').trim()}`;
    if (why || !smoke) {
      if (stage) rmSync(stage, { recursive: true, force: true });
      throw new Error(`${why} · kept ${VERSION}`);
    }
    prog.render(0.98, 'activating');
    activateStage(stage, prefix);
    if (manifest) cacheManifest(manifest);
    prog.render(1, 'done');
    prog.clear();
    const secs = prog.elapsed().toFixed(1);
    log(opts.json ? JSON.stringify({ updated: true, from: VERSION, to: target.version, seconds: Number(secs) }) : `${NAME} ${VERSION} → ${target.version} · updated in ${secs}s · https://github.com/${UPDATE_REPO()}/releases/tag/${target.tag}`);
    writeCache({ checked_at: Date.now(), channel, latest_version: pickLatest(releases, channel)?.version, via });
    return 0;
  } catch (e) {
    prog.clear();
    const msg = (e as Error).message;
    log(`update failed: ${msg}`);
    if (/do not match the release manifest|npm ci failed|npm install failed|smoke test failed/.test(msg)) log(reinstallHint(target.tag));
    return 1;
  } finally {
    rmSync(work, { recursive: true, force: true });
  }
}

function printChangelog(log: (s: string) => void, releases: Release[], from: string, to: string): void {
  const text = changelogBetween(releases, from, to);
  if (text) log(`\nWhat's new\n\n${text}`);
}

// ---------- whole-install manifest ----------
export const manifestName = (v: string) => `bscode-${v}.manifest.json`;
export const slimManifestName = (v: string) => `bscode-${v}.manifest.slim.json`;
export function cachedManifestPath(v: string): string { return join(paths.cache, manifestName(v)); }
function cacheManifest(m: Manifest): void {
  try { mkdirSync(paths.cache, { recursive: true, mode: 0o700 }); writeFileSync(cachedManifestPath(m.version), JSON.stringify(m), { mode: 0o600 }); } catch { /* best effort */ }
}
/** The release's manifest, checked against its SHA256SUMS entry. undefined when the release has none. */
async function fetchManifest(rel: Release, sums: Map<string, string>, dir: string, via: string): Promise<Manifest | undefined> {
  const name = manifestName(rel.version);
  if (!rel.assets.some((a) => a.name === name)) return undefined;
  const file = await downloadAsset(rel, name, dir, via);
  const want = sums.get(name);
  if (!want) throw new Error(`SHA256SUMS has no entry for ${name}`);
  const got = sha256File(file);
  if (want !== got) throw new Error(`checksum mismatch for ${name}: expected ${want}, got ${got}`);
  const m = JSON.parse(readFileSync(file, 'utf8')) as Manifest;
  if (m.version !== rel.version) throw new Error(`${name} is for version ${m.version}`);
  return m;
}

export interface VerifyOptions { manifest?: string; json?: boolean; log?: (s: string) => void; root?: string }
/**
 * `bscode update --verify`: compare the installed tree with the release manifest of the running
 * version. Manifest source: --manifest FILE, else the cached one from the last update/install,
 * else download it (checked against SHA256SUMS).
 */
export async function verifyInstall(opts: VerifyOptions = {}): Promise<number> {
  const log = opts.log ?? ((s: string) => process.stdout.write(s + '\n'));
  const root = opts.root ?? PACKAGE_ROOT;
  let m: Manifest | undefined;
  let source = '';
  try {
    if (opts.manifest) { m = JSON.parse(readFileSync(opts.manifest, 'utf8')); source = opts.manifest; }
    else if (existsSync(cachedManifestPath(VERSION))) { m = JSON.parse(readFileSync(cachedManifestPath(VERSION), 'utf8')); source = 'cache'; }
    else {
      const { releases, via } = await fetchReleases();
      const rel = releases.find((r) => r.version === VERSION);
      if (!rel) throw new Error(`no release ${VERSION} in ${UPDATE_REPO()}`);
      const work = mkdtempSync(join(tmpdir(), 'bscode-verify-'));
      try {
        const sums = parseSums(readFileSync(await downloadAsset(rel, 'SHA256SUMS', work, via), 'utf8'));
        m = await fetchManifest(rel, sums, work, via);
        if (!m) throw new Error(`release ${rel.tag} has no install manifest`);
        source = `release ${rel.tag} (sha256 checked against SHA256SUMS)`;
      } finally { rmSync(work, { recursive: true, force: true }); }
    }
    if (!m) throw new Error('no manifest');
    if (m.version !== VERSION) throw new Error(`manifest is for ${m.version}, this is ${VERSION}`);
    const fixed = fixNativeHelpers(root);
    const r = verifyTree(root, m);
    if (r.ok && source !== 'cache') cacheManifest(m);
    if (opts.json) log(JSON.stringify({ version: VERSION, root, manifest: source, manifest_root: m.root, ...r, fixed_modes: fixed }, null, 2));
    else {
      log(`${r.ok ? 'verified' : 'MISMATCH'}: ${NAME} ${VERSION} at ${root}`);
      log(`  manifest: ${source} · root ${m.root.slice(0, 16)}…`);
      log(`  ${summarizeVerify(r)}`);
      for (const f of [...r.mismatched, ...r.missing, ...r.extra].slice(0, 20)) log(`    ${f}`);
      if (!r.ok) log(reinstallHint(`v${VERSION}`, root));
    }
    return r.ok ? 0 : 1;
  } catch (e) {
    if (opts.json) log(JSON.stringify({ version: VERSION, ok: false, error: (e as Error).message }));
    else log(`verify failed: ${(e as Error).message}`);
    return 1;
  }
}
