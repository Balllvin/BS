// Round 5: Recursive Flint as a known free text model and the second step of the fallback chain.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawnSync } from 'node:child_process';

const root = mkdtempSync(join(tmpdir(), 'bs-r5-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
const models = await import('../dist/models.js');
const cfgm = await import('../dist/config.js');
const FLINT = 'recursive/flint-v1.0:free';

test('flint: curated free text model, second in the default :free fallback list, never offered for images', () => {
  const m = models.OPENROUTER_FREE.find((x) => x.id === FLINT);
  assert.ok(m, 'listed');
  assert.equal(m.contextWindow, 262144);
  assert.ok(!m.vision);
  const cfg = cfgm.DEFAULT_CONFIG;
  assert.equal(cfg.model, 'poolside/laguna-s-2.1:free', 'default unchanged');
  assert.equal(cfg.fallbackModels, undefined, 'no fixed chain in the config');
  assert.deepEqual(cfgm.DEFAULT_FREE_CHAIN.slice(0, 2), ['poolside/laguna-s-2.1:free', FLINT]);
  const text = models.fallbackChain(cfg, true).map((t) => t.model);
  assert.ok(text.includes(FLINT));
  assert.equal(models.isVisionModel('openrouter', FLINT, cfg), false);
  assert.ok(!models.visionCandidates(cfg).some((t) => t.model === FLINT), 'not offered for images');
});

test('flint: `bscode models` lists it', () => {
  const r = spawnSync(process.execPath, ['dist/cli.js', 'models'], { encoding: 'utf8', env: { ...process.env, BSCODE_NO_UPDATE_CHECK: '1' } });
  assert.equal(r.status, 0, r.stderr);
  assert.match(r.stdout, /recursive\/flint-v1\.0:free\s+262k/);
  rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
});
