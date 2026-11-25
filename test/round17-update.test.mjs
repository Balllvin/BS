// Round 17 (v0.2.18): after `bscode update`, "What's new" must not end on an older release's tarball and
// manifest hashes. Each release body carries its own `### Integrity` block; a jump over several versions
// printed all of them, so the last lines named e.g. bscode-0.2.16.tgz after installing 0.2.17.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const root = mkdtempSync(join(tmpdir(), 'bs-r17u-'));
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
const update = await import('../dist/update.js');

test('update notes: a multi-version jump ends on the installed release\'s Integrity block only', () => {
  const mk = (v, d) => ({ tag: `v${v}`, version: v, prerelease: false, draft: false, published: d, assets: [],
    notes: `- change ${v}\n\n### Integrity\n\n- \`bscode-${v}.tgz\` sha256 \`h${v}\`\n- \`bscode-${v}.manifest.json\` sha256 \`m${v}\`\n- check an install: \`bscode update --verify\`\n` });
  const list = [mk('0.2.15', '2026-10-22'), mk('0.2.16', '2026-10-23'), mk('0.2.17', '2026-10-24'), mk('0.2.18', '2026-10-24')];
  const text = update.changelogBetween(list, '0.2.15', '0.2.17');
  assert.match(text, /## v0\.2\.17[\s\S]*change 0\.2\.17[\s\S]*## v0\.2\.16[\s\S]*change 0\.2\.16/);
  assert.doesNotMatch(text, /bscode-0\.2\.16\.(tgz|manifest)/);
  assert.doesNotMatch(text, /0\.2\.18/);
  assert.match(text, /### Integrity of the installed v0\.2\.17\n\n- `bscode-0\.2\.17\.tgz` sha256 `h0\.2\.17`[\s\S]*bscode-0\.2\.17\.manifest\.json/);
  assert.equal((text.match(/Integrity/g) ?? []).length, 1);
  assert.ok(text.trimEnd().endsWith('`bscode update --verify`'));
  assert.deepEqual(update.splitIntegrity('- a'), { notes: '- a', integrity: '' });
  assert.equal(update.changelogBetween([{ ...mk('0.2.16'), notes: 'no block' }], '0.2.15', '0.2.16'), '## v0.2.16\nno block');
});
