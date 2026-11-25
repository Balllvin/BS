/**
 * Round 19. Provider keys and extra providers are shared with the harness app.
 * Isolated homes; this file never touches ~/.bs or ~/.dsh.
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const root = mkdtempSync(join(tmpdir(), 'bs-r19-'));
const harness = join(root, 'dsh');
process.env.BS_HOME = join(root, 'bshome');
process.env.BS_HARNESS_HOME = harness;
mkdirSync(join(harness, 'profiles', 'desktop'), { recursive: true });
writeFileSync(join(harness, '.credentials.yaml'), 'version: 1\nrefs:\n  OPENROUTER_API_KEY: "sk-or-v1-from-harness"\n  OPENCODE_API_KEY: "oc-key"\nrecords:\n  llm-pi-ai/signed-in:\n    kind: oauth\n');
writeFileSync(join(harness, 'profiles', 'desktop', 'cordis.patch.yml'), [
  '- id: llm-pi-ai',
  '  config:',
  '    providers:',
  '      opencode:',
  '        apiKeyEnv: OPENCODE_API_KEY',
  '      localbox:',
  '        baseURL: http://127.0.0.1:9/v1',
  '        apiKeyEnv: LOCALBOX_API_KEY',
  '',
].join('\n'));

const cfg = await import('../dist/config.js');
const watch = await import('../harness-plugin/session-watch.mjs');

test('a key stored by the harness app is the key bscode uses', () => {
  const k = cfg.resolveKey('openrouter');
  assert.equal(k.source, 'harness');
  assert.equal(k.value, 'sk-or-v1-from-harness');
  assert.equal(k.envName, 'OPENROUTER_API_KEY');
});

test('a key saved in bscode is written into the harness credential store', () => {
  cfg.saveKey('openrouter', 'sk-or-v1-from-bs');
  const text = readFileSync(join(harness, '.credentials.yaml'), 'utf8');
  assert.match(text, /OPENROUTER_API_KEY: "sk-or-v1-from-bs"/);
  assert.match(text, /llm-pi-ai\/signed-in:/, 'oauth records stay');
  assert.equal(cfg.resolveKey('openrouter').source, 'file');
});

test('harness providers are imported and BS providers are published', () => {
  cfg.syncProviders();
  const c = cfg.loadConfig();
  assert.equal(c.providers.opencode.baseURL, 'https://opencode.ai/zen');
  assert.equal(c.providers.opencode.api, 'anthropic-messages');
  assert.equal(c.providers.localbox.baseURL, 'http://127.0.0.1:9/v1');
  assert.equal(c.providers['signed-in'], undefined);
  const published = JSON.parse(readFileSync(join(harness, 'bs-providers.json'), 'utf8'));
  assert.equal(published.providers.localbox.baseURL, 'http://127.0.0.1:9/v1');
  assert.equal(published.providers.openrouter, undefined);
});

test('the selected model is the harness selection', () => {
  writeFileSync(join(harness, 'profiles', 'desktop', 'cordis.patch.yml'), [
    '- id: agent-default-model',
    '  config:',
    '    provider: openrouter',
    '    model: example/shared-model',
    '',
  ].join('\n'));
  assert.deepEqual(cfg.selectionIn(readFileSync(join(harness, 'profiles', 'desktop', 'cordis.patch.yml'), 'utf8')), { provider: 'openrouter', model: 'example/shared-model' });
  rmSync(join(harness, 'bs-model.json'), { force: true });
  cfg.syncProviders();
  const c = cfg.loadConfig();
  assert.equal(c.provider, 'openrouter');
  assert.equal(c.model, 'example/shared-model');
  cfg.publishSelection('openrouter', 'example/other-model');
  assert.equal(cfg.readSharedSelection().model, 'example/other-model');
  assert.match(readFileSync(join(harness, 'profiles', 'desktop', 'cordis.patch.yml'), 'utf8'), /model: example\/other-model/);
});

test('the harness plugin applies published providers and does not send an empty model list', () => {
  const rows = watch.sharedProviders(JSON.stringify({ providers: { localbox: { baseURL: 'http://127.0.0.1:9/v1', models: ['m'], apiKeyEnv: 'LOCALBOX_API_KEY' }, empty: { baseURL: 'http://x', models: [] } } }));
  assert.deepEqual(rows.localbox.models, [{ id: 'm' }]);
  assert.equal(rows.empty.models, undefined);
  assert.equal(rows.empty.api, 'openai-completions');
  assert.deepEqual(watch.selectionOf('id: agent-default-model\n  config:\n    provider: openrouter\n    model: "example/shared"\n'), { provider: 'openrouter', model: 'example/shared' });
});

after(() => { rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
