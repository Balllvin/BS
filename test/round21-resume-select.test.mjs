// Round 21: resume by full id reads that session's folder only; the OpenCode providers send their routing header
// in the generated patch; mouse drag reporting is on; chat text selection helpers cut, copy and encode correctly.
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const home = mkdtempSync(join(tmpdir(), 'bs-r21-'));
const store = mkdtempSync(join(tmpdir(), 'bs-r21s-'));
const ws = mkdtempSync(join(tmpdir(), 'bs-r21w-'));
process.env.BS_HOME = home;
process.env.BS_SESSION_STORE = store;
after(() => {
  for (const d of [home, store, ws]) rmSync(d, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
});

const sessions = await import('../dist/sessions.js');
const config = await import('../dist/config.js');
const modes = await import('../dist/modes.js');
const harness = await import('../dist/harness.js');
const mouse = await import('../dist/tui/mouse.js');
const select = await import('../dist/tui/select.js');

const ID = '9105e7dd-0411-4e55-8307-699186bde03a';
const dir = join(store, '--tmp-started-here--', ID);
mkdirSync(dir, { recursive: true });
writeFileSync(join(dir, 'session.v4.jsonl'), [
  { type: 'session', version: 4, id: ID, createdAt: 1, cwd: '/tmp/started-here' },
  { type: 'user/message', seq: 1, time: 1, data: { source: { kind: 'user' }, content: [{ type: 'text', text: 'hello there' }] } },
  { type: 'turn/end', seq: 2, time: 2, data: { reason: { kind: 'completed' } } },
].map((r) => JSON.stringify(r)).join('\n') + '\n');

test('resume by a full id finds the session in its own folder, with its folder recorded', () => {
  const m = sessions.findSessionMatches(ID);
  assert.equal(m.how, 'id');
  assert.equal(m.session?.id, ID);
  assert.equal(m.session?.cwd, '/tmp/started-here');
  assert.equal(sessions.findSession(ID)?.title, 'hello there');
});

test('an unknown id is not matched by a direct lookup', () => {
  assert.equal(sessions.findSessionMatches('00000000-0000-0000-0000-000000000000').session, undefined);
});

test('OpenCode providers get the x-opencode-session header while OpenRouter does not', () => {
  const providers = {
    opencode: { baseURL: 'https://opencode.ai/zen', models: [], api: 'anthropic-messages', keyEnv: 'OPENCODE_API_KEY' },
    'opencode-go': { baseURL: 'https://opencode.ai/zen/go', models: ['deepseek-v4.1-flash'], api: 'anthropic-messages', keyEnv: 'OPENCODE_GO_API_KEY' },
  };
  const c = { ...config.loadConfig(), provider: 'opencode-go', model: 'deepseek-v4.1-flash', providers };
  const patch = harness.buildPatch(c, modes.getMode('agent'), ws);
  const llm = patch.find((p) => p.id === 'llm-pi-ai').config.providers;
  assert.deepEqual(llm['opencode-go'].headers, { 'x-opencode-session': 'dsh' });
  assert.deepEqual(llm.opencode.headers, { 'x-opencode-session': 'dsh' });
  assert.equal(llm.openrouter.headers, undefined);
});

test('mouse reporting asks for button drag (1002) so chat text can be selected', () => {
  assert.equal(mouse.MOUSE_ON, '\x1b[?1000h\x1b[?1002h\x1b[?1006h');
  assert.ok(mouse.MOUSE_OFF.includes('\x1b[?1002l'));
});

test('a selection range is put in reading order whichever way it was dragged', () => {
  assert.deepEqual(select.normalizeSel([2, 5], [1, 3]), { a: [1, 3], b: [2, 5] });
  assert.deepEqual(select.normalizeSel([1, 9], [1, 3]), { a: [1, 3], b: [1, 9] });
});

test('markCols splits segments at the selected columns and keeps each segment style', () => {
  const line = [{ t: 'hello ', c: '#111' }, { t: 'world', b: true }];
  const out = select.markCols(line, 4, 8);
  assert.deepEqual(out.map((s) => s.t), ['hell', 'o ', 'wo', 'rld']);
  assert.equal(out[1].bg, '#1abc9c');
  assert.equal(out[0].bg, undefined);
  assert.equal(out[2].b, true);
});

test('selectedText cuts the first and last rows and joins the rest, trimming trailing spaces', () => {
  const rows = [[{ t: 'first line   ' }], [{ t: 'middle' }], [{ t: 'last one here' }]];
  assert.equal(select.selectedText(rows, [0, 6], [2, 4]), 'line\nmiddle\nlast');
  assert.equal(select.selectedText(rows, [1, 0], [1, 6]), 'middle');
});


test('web tools are on by default for OpenRouter, OpenCode and OpenCode Go models; an explicit setting wins; strict sandbox blocks them', () => {
  assert.equal(harness.webToolsOn({ provider: 'openrouter', sandbox: '' }), true);
  assert.equal(harness.webToolsOn({ provider: 'opencode-go', sandbox: '' }), true);
  assert.equal(harness.webToolsOn({ provider: 'opencode', sandbox: '' }), true);
  assert.equal(harness.webToolsOn({ provider: 'openrouter', webTools: false, sandbox: '' }), false);
  assert.equal(harness.webToolsOn({ provider: 'opencode-go', webTools: true, sandbox: '' }), true);
  assert.equal(harness.webToolsOn({ provider: 'openrouter', webTools: true, sandbox: 'strict' }), false);
});
