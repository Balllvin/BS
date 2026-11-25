/**
 * Round 18 (v0.2.19). Shared session store: BS and the harness app read the same tree.
 * Neither process has to be running. Isolated BS_HOME and BS_SESSION_STORE;
 * this file never touches ~/.bs or ~/.dsh.
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync, readFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const root = mkdtempSync(join(tmpdir(), 'bs-r17-'));
const store = join(root, 'store');
process.env.BS_HOME = join(root, 'bshome');
process.env.BS_SESSION_STORE = store;
mkdirSync(store, { recursive: true });

const sync = await import('../dist/sync.js');
const sessions = await import('../dist/sessions.js');
const watch = await import('../harness-plugin/session-watch.mjs');

function writeLog(id, prompt, reply) {
  const dir = join(store, 'proj', id);
  mkdirSync(dir, { recursive: true });
  const file = join(dir, 'session.jsonl');
  const rows = [
    { type: 'session', id, cwd: '/work', createdAt: 1, version: 4, isSeeded: false, delegationDepth: 0 },
    { type: 'turn/start', seq: 0, time: 1, data: { turn: 1 } },
    { type: 'user/message', seq: 1, time: 2, data: { role: 'user', id: `u-${id}`, content: [{ type: 'text', text: prompt }], source: { kind: 'user' } } },
    { type: 'assistant/message', seq: 2, time: 3, data: { turn: 1, step: 1, message: { role: 'assistant', id: `a-${id}`, content: [{ type: 'text', text: reply }], source: { kind: 'model' } } } },
    { type: 'tool/call', seq: 3, time: 4, data: { turn: 1, step: 1, callId: `c-${id}`, name: 'bash', arguments: '{"command":"pwd"}' } },
    { type: 'turn/end', seq: 4, time: 5, data: { turn: 1, reason: { kind: 'completed' } } },
  ];
  writeFileSync(file, rows.map((r) => JSON.stringify(r)).join('\n') + '\n');
  return file;
}

test('harness closed: a log written into the shared store is listed by BS', () => {
  const file = writeLog('from-harness', 'hello from the harness app', 'seen');
  const listed = sessions.listSessions();
  const hit = listed.find((s) => s.id === 'from-harness');
  assert.ok(hit, 'session is listed');
  assert.equal(hit.file, file);
  assert.equal(hit.firstPrompt, 'hello from the harness app');
  assert.equal(hit.turns, 1);
  const msgs = sync.readSyncMessages(file);
  assert.equal(msgs.find((m) => m.role === 'user')?.text, 'hello from the harness app');
  assert.equal(msgs.find((m) => m.role === 'tool')?.toolName, 'bash');
});

test('BS closed: an append is visible to a later reader, and the same id is not stored twice', async () => {
  const dir = join(store, 'proj', 'from-bs');
  mkdirSync(dir, { recursive: true });
  const file = join(dir, 'session.jsonl');
  writeFileSync(file, JSON.stringify({ type: 'session', id: 'from-bs', cwd: '/work', createdAt: 1 }) + '\n');
  assert.equal(await sync.appendMessage(file, { id: 'm1', role: 'user', text: 'prompt from bscode' }), true);
  assert.equal(await sync.appendMessage(file, { id: 'm1', role: 'user', text: 'prompt from bscode' }), false);
  const msgs = sync.readSyncMessages(file);
  assert.equal(msgs.filter((m) => m.id === 'm1').length, 1);
  assert.equal(msgs[0].text, 'prompt from bscode');
  const lines = readFileSync(file, 'utf8').trim().split('\n');
  for (const line of lines) JSON.parse(line);
});

test('both open: a watcher sees the other side append', async () => {
  const dir = join(store, 'proj', 'live');
  mkdirSync(dir, { recursive: true });
  const file = join(dir, 'session.jsonl');
  writeFileSync(file, JSON.stringify({ type: 'session', id: 'live', cwd: '/work', createdAt: 1 }) + '\n');
  let hits = 0;
  const watcher = sync.watchPath(store, () => { hits++; });
  await sync.appendMessage(file, { id: 'live-1', role: 'assistant', text: 'arrived while both were open' });
  const deadline = Date.now() + 2500;
  while (hits === 0 && Date.now() < deadline) await new Promise((r) => setTimeout(r, 40));
  watcher.close();
  assert.ok(hits > 0, 'watch fired');
  assert.equal(sync.readSyncMessages(file).some((m) => m.text === 'arrived while both were open'), true);
});

test('same moment: two writers keep both messages and a parseable log', async () => {
  const dir = join(store, 'proj', 'race');
  mkdirSync(dir, { recursive: true });
  const file = join(dir, 'session.jsonl');
  writeFileSync(file, JSON.stringify({ type: 'session', id: 'race', cwd: '/work', createdAt: 1 }) + '\n');
  await Promise.all([
    sync.appendMessage(file, { id: 'left', role: 'user', text: 'left' }),
    sync.appendMessage(file, { id: 'right', role: 'assistant', text: 'right' }),
  ]);
  const lines = readFileSync(file, 'utf8').trim().split('\n');
  const rows = lines.map((l) => JSON.parse(l));
  const ids = sync.messagesOf(rows).map((m) => m.id).sort();
  assert.deepEqual(ids, ['left', 'right']);
});

test('a shown row is not painted again; a new row from the other app is', () => {
  const log = [
    { id: 'u1', seq: 1, role: 'user', text: 'hi' },
    { id: 'a1', seq: 2, role: 'assistant', text: 'hello' },
    { id: 'u2', seq: 3, role: 'user', text: 'hi' },
  ];
  const shown = [{ role: 'user', text: 'hi' }, { role: 'assistant', text: 'hello' }];
  const extra = sync.extraMessages(log, shown);
  assert.deepEqual(extra.map((m) => m.id), ['u2']);
});

test('a session id resolves without reading sibling logs', async () => {
  const sessions = await import('../dist/sessions.js');
  writeLog('only-this', 'ping', 'pong');
  assert.equal(sessions.sessionFile('only-this'), join(store, 'proj', 'only-this', 'session.jsonl'));
  assert.equal(sessions.sessionFile('missing-id'), undefined);
});

test('the harness watch reads only the notice file', () => {
  const seen = new Set();
  const ids = watch.idsIn('from-harness\nwatch-id\nfrom-harness\n', seen);
  assert.deepEqual(ids, ['from-harness', 'watch-id']);
  assert.deepEqual(watch.idsIn('watch-id\nnew-one\n', seen), ['new-one']);
});

test('desktop watch install does not edit the real harness home from a test', () => {
  sync.installDesktopWatch('file:///tmp/session-watch.mjs');
  assert.equal(process.env.BS_SESSION_STORE, store);
});

test('opening uses the cached OpenRouter list, curated rows kept', async () => {
  const { mkdirSync, writeFileSync } = await import('node:fs');
  const { join } = await import('node:path');
  const models = await import('../dist/models.js');
  const cfg = await import('../dist/config.js');
  const cacheDir = join(process.env.BS_HOME, 'cache');
  mkdirSync(cacheDir, { recursive: true });
  writeFileSync(join(cacheDir, 'openrouter-models.json'), JSON.stringify({
    at: Date.now(),
    models: [{ id: 'example/brand-new', context: 32000, vision: true, tools: true, free: false }],
  }));
  const ids = models.modelsFor('openrouter', cfg.DEFAULT_CONFIG).map((m) => m.id);
  assert.ok(ids.includes('example/brand-new'));
  assert.ok(ids.includes('poolside/laguna-s-2.1:free'));
  assert.equal(models.modelsFor('openrouter', cfg.DEFAULT_CONFIG).find((m) => m.id === 'example/brand-new').vision, true);
});

test('model search keeps each provider id and puts the current provider first', async () => {
  const models = await import('../dist/models.js');
  const direct = { provider: 'direct', model: 'local-model', providers: { direct: { baseURL: 'http://127.0.0.1:9/v1', models: ['local-model'] } }, openrouterModels: [] };
  const hits = models.searchModels('local', direct);
  assert.equal(hits[0].provider, 'direct');
  assert.equal(hits[0].id, 'local-model');
  const or = models.searchModels('laguna', { provider: 'openrouter', model: 'poolside/laguna-s-2.1:free', providers: {}, openrouterModels: [] });
  assert.equal(or[0].provider, 'openrouter');
  assert.equal(or[0].id, 'poolside/laguna-s-2.1:free');
});

test('a project path encodes to the harness directory name', async () => {
  const sessions = await import('../dist/sessions.js');
  assert.equal(sessions.projectKey('/Users/dev/src'), '--Users-dev-src--');
  assert.equal(sessions.sessionTitle('', '/Users/dev/src/org/bs'), 'bs chat');
  assert.equal(sessions.sessionTitle('  fix the picker  ', '/tmp'), 'fix the picker');
});

test('a short OpenRouter payload is not a catalogue', () => {
  assert.deepEqual(watch.openRouterEntries({ data: [{ id: 'only-one' }] }), []);
  const body = { data: Array.from({ length: 20 }, (_, i) => ({ id: `m${i}`, name: `M ${i}`, context_length: 1000, architecture: { output_modalities: ['text'], input_modalities: ['text'] } })) };
  assert.equal(watch.openRouterEntries(body).length, 20);
});

after(() => { rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });

test('the desktop watch entry follows the installed package', () => {
  const old = '- insert:\n  - id: bs-session-watch\n    name: "file:///old/place/session-watch.mjs"\n    config:\n      notice: "/h/.dsh/bs-sync-notice"\n- id: other\n  name: keep\n';
  const next = sync.refreshWatchEntry(old, 'file:///new/place/session-watch.mjs');
  assert.ok(next.includes('    name: "file:///new/place/session-watch.mjs"'));
  assert.ok(!next.includes('/old/place'));
  assert.ok(next.includes('  name: keep'));
  assert.equal(sync.refreshWatchEntry(next, 'file:///new/place/session-watch.mjs'), next);
  const folded = '- insert:\n  - id: bs-session-watch\n    name: >-\n      file:///old/x.mjs\n    config:\n      notice: n\n';
  assert.equal(sync.refreshWatchEntry(folded, 'file:///n.mjs'), '- insert:\n  - id: bs-session-watch\n    name: "file:///n.mjs"\n    config:\n      notice: n\n');
});

test('session-watch never throws into dsh: no settings service, then disposed early', async () => {
  const throwing = new Proxy({}, { get(_t, prop) {
    if (prop === 'get') return () => { throw new Error('cannot get property "settings" without inject'); };
    if (prop === 'effect') return (fn) => { disposers.push(fn()); };
    if (prop === 'emit') return () => {};
    throw new Error(`cannot get property "${String(prop)}" without inject`);
  } });
  const disposers = [];
  const errors = [];
  const onErr = (e) => errors.push(e);
  process.on('uncaughtException', onErr);
  process.on('unhandledRejection', onErr);
  try {
    assert.equal(watch.settingsOf(throwing), undefined);
    watch.apply(throwing, { notice: join(store, 'no-such-notice') });
    await new Promise((r) => setTimeout(r, 300));
    for (const d of disposers) d();
    await new Promise((r) => setTimeout(r, 1800));
    // A context with no `get` at all and no dispose hook still never throws.
    const bare = new Proxy({}, { get(_t, prop) { throw new Error(`cannot get property "${String(prop)}" without inject`); } });
    watch.apply(bare, { notice: join(store, 'no-such-notice') });
    await new Promise((r) => setTimeout(r, 1800));
  } finally {
    process.off('uncaughtException', onErr);
    process.off('unhandledRejection', onErr);
  }
  assert.deepEqual(errors, []);
});
