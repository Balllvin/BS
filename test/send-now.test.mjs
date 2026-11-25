import assert from 'node:assert/strict';
import test from 'node:test';

test('empty Enter sends the selected row, or the top row only while a turn runs', async () => {
  const q = await import('../dist/tui/queue.js');
  assert.equal(q.enterQueue('', 2, 1, true), 1);
  assert.equal(q.enterQueue('', 2, -1, true), 0);
  assert.equal(q.enterQueue('', 2, -1, false), 0);
  assert.equal(q.enterQueue('hello', 2, 1, true), null);
  assert.deepEqual(q.injectTarget('now', 1, -1), { kind: 'composer' });
  assert.deepEqual(q.injectTarget('', 2, 1), { kind: 'item', index: 1 });
  assert.equal(q.injectTarget('', 0, -1), null);
});

test('a mouse report with the ESC already eaten is not text', async () => {
  const mouse = await import('../dist/tui/mouse.js');
  const p = new mouse.TermEventParser();
  const r = p.feed('[<65;56;43M');
  assert.equal(r.text, '');
  assert.equal(r.events[0].kind, 'wheel');
  assert.equal(r.events[0].wheel, 'down');
});

test('requests do not copy a model output cap', async () => {
  const loader = await import('../dist/policy-loader.js');
  const src = `const defaulted = config.maxTokens === void 0 && info.defaultMaxTokens !== void 0 ? {\n\t\t\t\t...config,\n\t\t\t\tmaxTokens: info.defaultMaxTokens\n\t\t\t} : config;`;
  assert.equal(loader.patchNoOutputCap(src), 'const defaulted = config;');
});
