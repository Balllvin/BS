import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, statSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

process.env.BS_HOME = mkdtempSync(join(tmpdir(), 'bs-test-'));
after(() => rmSync(process.env.BS_HOME, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));
for (const k of ['BS_OPENROUTER_API_KEY', 'OPENROUTER_API_KEY', 'BS_MODEL', 'BS_MODE', 'BS_PROVIDER']) delete process.env[k];

const cfg = await import('../dist/config.js');
const modes = await import('../dist/modes.js');
const harness = await import('../dist/harness.js');
const models = await import('../dist/models.js');

test('keys are stored with 0600 perms and resolved from file', () => {
  cfg.ensureHome();
  cfg.saveKey('openrouter', 'test-key-not-real');
  assert.equal(statSync(cfg.paths.keys).mode & 0o777, 0o600);
  assert.equal(statSync(cfg.paths.home ?? process.env.BS_HOME).mode & 0o777, 0o700);
  assert.deepEqual(cfg.resolveKey('openrouter'), { value: 'test-key-not-real', source: 'file' });
});

test('env key wins over the stored key', () => {
  process.env.BS_OPENROUTER_API_KEY = 'env-key-not-real';
  assert.equal(cfg.resolveKey('openrouter').source, 'env');
  delete process.env.BS_OPENROUTER_API_KEY;
});

test('harness patch never contains a key', () => {
  const c = cfg.effectiveConfig();
  const file = harness.writePatch(c, modes.getMode('ask'));
  const text = readFileSync(file, 'utf8');
  assert.ok(!text.includes('test-key-not-real'));
  assert.equal(statSync(file).mode & 0o777, 0o600);
});

test('modes cycle and map to sandbox policies', () => {
  assert.deepEqual(modes.MODES.map((m) => m.id), ['plan', 'ask', 'auto', 'always-approve', 'dont-ask']);
  assert.equal(modes.nextMode('ask').id, 'plan');
  assert.equal(modes.nextMode('plan').id, 'auto');
  assert.equal(modes.nextMode('auto').id, 'always-approve');
  assert.equal(modes.nextMode('dont-ask').id, 'plan');
  assert.equal(modes.nextMode('yolo').id, 'ask');
  assert.equal(modes.getMode('agent').id, 'auto');
});

test('default model is a free OpenRouter model', () => {
  assert.equal(cfg.DEFAULT_CONFIG.provider, 'openrouter');
  assert.match(cfg.DEFAULT_CONFIG.model, /:free$/);
});

test('rate limits and bad model ids trigger fallback', () => {
  assert.ok(models.isRateLimitOrUnavailable('429 Too Many Requests'));
  assert.ok(models.isRateLimitOrUnavailable('400: x is not a valid model ID'));
  assert.ok(!models.isRateLimitOrUnavailable('401 unauthorized'));
});
