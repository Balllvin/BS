#!/usr/bin/env node
// Build native release archive for the current platform, generate SHA256SUMS & NOTES.md.
//   node scripts/release.mjs [--dry-run] [--prerelease] [--repo owner/name]
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync, mkdtempSync, mkdirSync, copyFileSync, rmSync, existsSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const args = process.argv.slice(2);
const dry = args.includes('--dry-run');
const pre = args.includes('--prerelease');
const skipChecks = args.includes('--skip-checks');
const repoIdx = args.indexOf('--repo');
let repo = 'Balllvin/BS';
if (repoIdx !== -1) {
  const rv = args[repoIdx + 1];
  if (!rv || rv.startsWith('-')) { console.error('release.mjs: --repo requires owner/name'); process.exit(2); }
  repo = rv;
}

const bsHeader = readFileSync(join(root, 'src', 'bs.h'), 'utf8');
const vm = /^#define\s+BS_VERSION\s+"([^"]+)"/m.exec(bsHeader);
if (!vm) throw new Error('BS_VERSION not found in src/bs.h');
const v = vm[1];
const tag = `v${v}`;

const changelog = readFileSync(join(root, 'CHANGELOG.md'), 'utf8');
const cm = new RegExp(`^## ${tag.replace(/\./g, '\\.')}\\b[^\\n]*\\n([\\s\\S]*?)(?=^## v|$(?![\\s\\S]))`, 'm').exec(changelog);
if (!cm) { console.error(`CHANGELOG.md has no "## ${tag}" section`); process.exit(1); }
const notes = cm[1].trim();

const os = process.platform === 'darwin' ? 'darwin' : 'linux';
const arch = process.arch === 'arm64' ? 'arm64' : 'x86_64';
const platform = `${os}-${arch}`;
const archive = `bscode-${v}-${platform}.tar.gz`;

execFileSync('make', ['clean'], { cwd: root, stdio: 'inherit' });
if (!skipChecks) {
  execFileSync('make', ['check-structure'], { cwd: root, stdio: 'inherit' });
  execFileSync('make', [], { cwd: root, stdio: 'inherit' });
  execFileSync('make', ['test'], { cwd: root, stdio: 'inherit' });
  execFileSync('make', ['brand-check'], { cwd: root, stdio: 'inherit' });
} else {
  execFileSync('make', [], { cwd: root, stdio: 'inherit' });
}
const bin = join(root, 'build', 'bscode');
if (!existsSync(bin)) throw new Error(`missing binary ${bin}`);

const out = mkdtempSync(join(tmpdir(), 'bscode-release-'));
const stage = join(out, 'stage');
mkdirSync(stage, { recursive: true });
copyFileSync(bin, join(stage, 'bscode'));
for (const doc of ['HARNESSES.md', 'CREDITS.md', 'NOTICE', 'LICENSE', 'README.md', 'COMMANDS.md', 'SECURITY.md', 'CHANGELOG.md']) {
  if (existsSync(join(root, doc))) copyFileSync(join(root, doc), join(stage, doc));
}
const archivePath = join(out, archive);
const tarArgs = [...(os === 'darwin' ? ['--no-xattrs', '--no-mac-metadata'] : []), '-czf', archivePath, '-C', stage, '.'];
execFileSync('tar', tarArgs, { env: { ...process.env, COPYFILE_DISABLE: '1' } });
rmSync(stage, { recursive: true, force: true });
copyFileSync(join(root, 'install.sh'), join(out, 'install.sh'));

const sum = (f) => createHash('sha256').update(readFileSync(join(out, f))).digest('hex');
const sums = [archive, 'install.sh'].map((f) => `${sum(f)}  ${f}`).join('\n') + '\n';
writeFileSync(join(out, 'SHA256SUMS'), sums);

const integrity = [
  '### Integrity',
  '',
  `- \`${archive}\` sha256 \`${sum(archive)}\` (${(statSync(archivePath).size / 1024 / 1024).toFixed(2)} MB compressed native binary)`,
  `- Check an install: \`bscode update --verify\``,
].join('\n');
writeFileSync(join(out, 'NOTES.md'), `${notes}\n\n${integrity}\n`);
console.log(`${tag} (${platform}): ${(statSync(bin).size / 1024 / 1024).toFixed(2)} MB binary · ${(statSync(archivePath).size / 1024 / 1024).toFixed(2)} MB tarball\n${sums}`);

if (dry) {
  console.log(`dry run: assets in ${out}`);
  process.exit(0);
}

try {
  execFileSync('gh', ['release', 'view', tag, '-R', repo], { cwd: root, stdio: 'ignore' });
  console.error(`release.mjs: release ${tag} already exists in ${repo}`);
  rmSync(out, { recursive: true, force: true });
  process.exit(1);
} catch { /* release does not exist yet */ }
const head = execFileSync('git', ['rev-parse', 'HEAD'], { cwd: root, encoding: 'utf8' }).trim();
execFileSync('gh', ['release', 'create', tag, '-R', repo, '--target', head, '--title', `BS ${tag}`, '--notes-file', join(out, 'NOTES.md'), ...(pre ? ['--prerelease'] : []), archivePath, join(out, 'SHA256SUMS'), join(out, 'install.sh')], { cwd: root, stdio: 'inherit' });
rmSync(out, { recursive: true, force: true });
