/**
 * install.sh's verifier, run from the staged tree itself:
 *   node dist/selfcheck.js <staged root> <manifest.json> [--old-shrinkwrap <path>]
 * fixNativeHelpers + a manifest check scoped to what the install could have changed: the app
 * plus the package dirs whose lock entry changed vs the previous install's shrinkwrap. A fresh
 * install (no --old-shrinkwrap) verifies every file. Exit 0 on match, 1 on any mismatch.
 */
import { readFileSync } from 'node:fs';
import { join } from 'node:path';
import { fixNativeHelpers, summarizeVerify, verifySlim, verifyTree, type Manifest, type SlimManifest } from './integrity.js';
import { changedDepDirs, changedTopDirs, updateScope } from './install.js';

const [root, manifestPath] = process.argv.slice(2);
if (!root || !manifestPath) { console.error('usage: selfcheck.js <root> <manifest> [--old-shrinkwrap <path>]'); process.exit(2); }
const m = JSON.parse(readFileSync(manifestPath, 'utf8')) as Manifest & SlimManifest;
fixNativeHelpers(root);
let changed: string[] | undefined;
const oi = process.argv.indexOf('--old-shrinkwrap');
if (oi > 0 && process.argv[oi + 1]) {
  changed = changedDepDirs(
    JSON.parse(readFileSync(process.argv[oi + 1], 'utf8')),
    JSON.parse(readFileSync(join(root, 'npm-shrinkwrap.json'), 'utf8')),
  );
}
const r = m.dirs ? verifySlim(root, m, changed ? changedTopDirs(changed) : undefined) : verifyTree(root, m, changed ? updateScope(changed) : undefined);
console.log((r.ok ? 'verified install: ' : 'MISMATCH: ') + summarizeVerify(r) + ' · root ' + m.root.slice(0, 16) + '…');
for (const f of [...r.mismatched, ...r.missing, ...r.extra].slice(0, 20)) console.log('  ' + f);
process.exit(r.ok ? 0 : 1);
