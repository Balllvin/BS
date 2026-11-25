#!/usr/bin/env node
// Cut a GitHub release: npm pack -> bscode-<v>.tgz, the whole-install manifest, SHA256SUMS,
// install.sh; notes from CHANGELOG.md plus an integrity section.
//   node scripts/release.mjs [--dry-run] [--prerelease] [--repo owner/name]
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';
import { readFileSync, writeFileSync, mkdtempSync, copyFileSync, rmSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = join(dirname(fileURLToPath(import.meta.url)), '..');
const args = process.argv.slice(2);
const dry = args.includes('--dry-run');
const pre = args.includes('--prerelease');
const repo = args.includes('--repo') ? args[args.indexOf('--repo') + 1] : 'Balllvin/BS';
const pkg = JSON.parse(readFileSync(join(root, 'package.json'), 'utf8'));
const v = pkg.version; const tag = `v${v}`;
const changelog = readFileSync(join(root, 'CHANGELOG.md'), 'utf8');
const m = new RegExp(`^## ${tag.replace(/\./g, '\\.')}\\b[^\\n]*\\n([\\s\\S]*?)(?=^## v|$(?![\\s\\S]))`, 'm').exec(changelog);
if (!m) { console.error(`CHANGELOG.md has no "## ${tag}" section`); process.exit(1); }
const notes = m[1].trim();
const shrink = JSON.parse(readFileSync(join(root, 'npm-shrinkwrap.json'), 'utf8'));
if (shrink.version !== v || shrink.packages?.['']?.version !== v) { console.error(`npm-shrinkwrap.json is at ${shrink.version}, package.json at ${v}; run npm install --package-lock-only`); process.exit(1); }
const { buildManifest, slimify } = await import(join(root, 'dist', 'integrity.js'));

const out = mkdtempSync(join(tmpdir(), 'bscode-release-'));
const run = (cmd, a, o = {}) => execFileSync(cmd, a, { cwd: root, stdio: ['ignore', 'pipe', 'inherit'], ...o })?.toString() ?? '';
const packed = JSON.parse(run('npm', ['pack', '--json', '--pack-destination', out]))[0];
const tgz = join(out, packed.filename);
if (packed.filename !== `bscode-${v}.tgz`) throw new Error(`unexpected pack name ${packed.filename}`);
if (!packed.files.some((f) => f.path === 'npm-shrinkwrap.json')) throw new Error('npm-shrinkwrap.json is not in the package');
copyFileSync(join(root, 'install.sh'), join(out, 'install.sh'));
// Install the tarball exactly as install.sh and `update` do (unpack, `npm ci` from the shipped
// shrinkwrap, no install scripts) and hash every file of the installed tree.
const { stageTarball } = await import(join(root, 'dist', 'install.js'));
const prefix = mkdtempSync(join(tmpdir(), 'bscode-manifest-'));
const installed = stageTarball(tgz, prefix);
if (!existsSync(join(installed, 'npm-shrinkwrap.json'))) throw new Error('installed tree has no npm-shrinkwrap.json');
const manifest = buildManifest(installed, JSON.parse(readFileSync(join(installed, 'npm-shrinkwrap.json'), 'utf8')));
const manifestName = `bscode-${v}.manifest.json`;
writeFileSync(join(out, manifestName), JSON.stringify(manifest, null, 1) + '\n');
const slimName = `bscode-${v}.manifest.slim.json`;
writeFileSync(join(out, slimName), JSON.stringify(slimify(manifest), null, 1) + '\n');
rmSync(prefix, { recursive: true, force: true });
const sum = (f) => createHash('sha256').update(readFileSync(join(out, f))).digest('hex');
const sums = [packed.filename, manifestName, slimName, 'install.sh'].map((f) => `${sum(f)}  ${f}`).join('\n') + '\n';
writeFileSync(join(out, 'SHA256SUMS'), sums);
const lockPkgs = Object.keys(shrink.packages).filter(Boolean).length;
const integrity = [
  '### Integrity',
  '',
  `- \`${packed.filename}\` sha256 \`${sum(packed.filename)}\``,
  `- \`${manifestName}\` sha256 \`${sum(manifestName)}\`: ${Object.keys(manifest.files).length} installed files (${manifest.platform}), root hash \`${manifest.root}\``,
  `- dependencies: \`install.sh\` and \`bscode update\` unpack the tarball and run \`npm ci --omit=dev --ignore-scripts\` against the shipped \`npm-shrinkwrap.json\` (${lockPkgs} packages, exact versions with npm integrity hashes), then check every installed file against the manifest before the install goes live. Plain \`npm install -g bscode-${v}.tgz\` is not reproducible (npm can resolve newer transitive versions) and will not match the manifest`,
  `- check an install: \`bscode update --verify\``,
].join('\n');
writeFileSync(join(out, 'NOTES.md'), notes + '\n\n' + integrity + '\n');
console.log(`${tag}: ${packed.files.length} files, ${(packed.size / 1024).toFixed(0)} KB packed · manifest ${Object.keys(manifest.files).length} installed files, root ${manifest.root}\n${sums}`);
const leaked = packed.files.map((f) => f.path).filter((p) => /(^|\/)(\.env|keys\.json|credentials\.ya?ml|evidence\/)/.test(p));
if (leaked.length) throw new Error(`refusing to ship: ${leaked.join(', ')}`);
if (dry) { console.log(`dry run: assets in ${out}`); process.exit(0); }
const head = run('git', ['rev-parse', 'HEAD']).trim();
run('gh', ['release', 'create', tag, '-R', repo, '--target', head, '--title', `BS ${tag}`, '--notes-file', join(out, 'NOTES.md'), ...(pre ? ['--prerelease'] : []),
  tgz, join(out, manifestName), join(out, slimName), join(out, 'SHA256SUMS'), join(out, 'install.sh')], { stdio: 'inherit' });
console.log(`released ${tag} at ${head.slice(0, 7)}`);
rmSync(out, { recursive: true, force: true });
