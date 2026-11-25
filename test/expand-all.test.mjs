// Ctrl+E (expandAll) opens thought blocks only. Tool groups stay folded until Enter, o, or click.
import { test } from 'node:test';
import assert from 'node:assert/strict';

const T = await import('../dist/tui/transcript.js');
const plain = (l) => l.map((s) => s.t).join('');
const tool = (id, command) => ({ kind: 'tool', id, title: 'bash', status: 'completed', output: 'secret-output', rawInput: { command } });
const thought = (text) => ({ kind: 'thought', text, open: false, ms: 2300 });

test('expandAll opens thoughts only, not tool groups', () => {
  const sub = { kind: 'tool', id: 's', title: 'subagent', status: 'completed', output: '', rawInput: { description: 'Audit', prompt: 'secret prompt' }, subEnd: 1, subOk: true, subText: 'secret result' };
  const es = [thought('the hidden reasoning'), tool('a', 'ls src'), sub];
  const render = T.createTranscriptRenderer(() => []);
  const base = { width: 80, tick: 0, now: 0, expanded: new Set() };
  const text = (o) => render(es, o).lines.map(plain).join('\n');
  const closed = text(base);
  const all = text({ ...base, expandAll: true });
  assert.match(closed, /Thought for 2\.3s/);
  assert.doesNotMatch(closed, /the hidden reasoning/);
  assert.match(all, /the hidden reasoning/);
  assert.match(all, /Ran ls src/);
  assert.doesNotMatch(all, /\$ ls src/);
  assert.doesNotMatch(all, /secret-output/);
  assert.doesNotMatch(all, /secret prompt/);
  assert.doesNotMatch(all, /secret result/);
  const opened = text({ ...base, expanded: new Set(['tools:a']) });
  assert.match(opened, /\$ ls src/);
  assert.match(opened, /secret-output/);
  assert.doesNotMatch(opened, /the hidden reasoning/);
});
