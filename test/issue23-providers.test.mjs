import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mergeProviderRows, providersInProfile, addProfileProvider } from '../dist/config.js';

test('provider names match ignoring case and model ids are united', () => {
  const rows = mergeProviderRows([
    { name: 'Local', baseURL: 'http://127.0.0.1:9/v1', models: ['a', 'b'] },
    { name: 'local', baseURL: 'http://127.0.0.1:8/v1', models: ['b', 'c'] },
    { name: 'opencode-go', baseURL: 'https://example.test/go', models: [], api: 'anthropic-messages' },
    { name: 'signed-in', baseURL: '', models: ['one'], native: true },
  ]);
  const local = rows.find((r) => r.name.toLowerCase() === 'local');
  assert.equal(local.name, 'Local');
  assert.equal(local.baseURL, 'http://127.0.0.1:9/v1');
  assert.deepEqual(local.models, ['a', 'b', 'c']);
  assert.equal(rows.some((r) => r.name === 'opencode-go'), true);
  assert.equal(rows.some((r) => r.name === 'signed-in' && r.native), true);
});

test('a profile provider with no URL is still listed, and a new one is added once', () => {
  const text = '- id: llm-pi-ai\n  config:\n    providers:\n      opencode-go:\n        baseURL: https://example.test/go\n      signed-in:\n        displayName: Signed in\n- id: other\n';
  const rows = providersInProfile(text);
  assert.equal(rows.find((r) => r.name === 'opencode-go').baseURL, 'https://example.test/go');
  assert.equal(rows.some((r) => r.name === 'signed-in'), true);
  const once = addProfileProvider(text, { name: 'desk', baseURL: 'http://127.0.0.1:1/v1', models: ['m'] });
  assert.equal(addProfileProvider(once, { name: 'Desk', baseURL: 'http://127.0.0.1:1/v1', models: ['m'] }), once);
  assert.match(once, /desk:/);
});
