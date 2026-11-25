// R19 integration fixes: one "Ran N commands" group across thoughts, no duplicate or stuck tool rows,
// the subagent setup folded into the subagent line (no notice row).
import { test } from 'node:test';
import assert from 'node:assert/strict';

const T = await import('../dist/tui/transcript.js');
const { entryLines } = await import('../dist/tui/lines.js');
const plain = (l) => l.map((s) => s.t).join('');
const tool = (id, command, status = 'completed') => ({ kind: 'tool', id, title: 'bash', status, output: 'ok', rawInput: { command } });
const thought = (text) => ({ kind: 'thought', text, open: false });

test('a thought between tool calls does not split the Ran N commands group', () => {
  const es = [{ kind: 'user', text: 'go' }, tool('a', 'ls'), thought('next'), tool('b', 'pwd'), thought('more'), thought('and more'), tool('c', 'date')];
  const blocks = T.groupEntries(es);
  assert.deepEqual(blocks.map((b) => b.type), ['user', 'tools']);
  assert.equal(blocks[1].entries.length, 3);
  const r = T.createTranscriptRenderer((e, w, t) => entryLines(e, w, t, { showThinking: false }))(es, { width: 80, tick: 0, now: 0, expanded: new Set() });
  const text = r.lines.map(plain).join('\n');
  assert.match(text, /Ran 3 commands/);
  assert.doesNotMatch(text, /Thought/);
});

test('a thought after the last call (streaming, or before the reply) stays its own block', () => {
  assert.deepEqual(T.groupEntries([tool('a', 'ls'), thought('hm')]).map((b) => b.type), ['tools', 'thought']);
  assert.deepEqual(T.groupEntries([tool('a', 'ls'), thought('hm'), { kind: 'assistant', text: 'done' }]).map((b) => b.type), ['tools', 'thought', 'assistant']);
  // A subagent call after the thought is its own block, so the thought is not folded into the group either.
  const sub = { kind: 'tool', id: 's', title: 'subagent', status: 'completed', output: '', rawInput: { description: 'x' } };
  assert.deepEqual(T.groupEntries([tool('a', 'ls'), thought('hm'), sub]).map((b) => b.type), ['tools', 'thought', 'subagent']);
});

test('a tool call sent twice is one row, and a finished call never spins again', () => {
  let es = T.applyToolCall([], { ...tool('a', 'ls', 'in_progress'), at: 1 });
  es = es.map((e) => ({ ...e, status: 'completed', output: 'src' }));
  es = T.applyToolCall(es, { ...tool('a', 'ls', 'in_progress'), output: '' });
  assert.equal(es.length, 1);
  assert.equal(es[0].status, 'completed');
  assert.equal(es[0].output, 'src');
  es = T.applyToolCall(es, tool('b', 'pwd', 'in_progress'));
  assert.equal(es.length, 2);
  // An older, superseded (stale) attempt with the same id does not swallow the new call.
  const stale = [{ ...tool('c', 'x'), stale: true }];
  assert.equal(T.applyToolCall(stale, tool('c', 'x', 'in_progress')).length, 2);
});

test('a call still running when the turn ends stops spinning; background subagents keep running', () => {
  const sub = { kind: 'tool', id: 's', title: 'subagent', status: 'in_progress', output: '', rawInput: { description: 'x' } };
  const es = T.settleRunningTools([tool('a', 'ls', 'in_progress'), tool('b', 'pwd'), sub], 5);
  assert.equal(es[0].status, 'failed');
  assert.equal(es[0].output, 'ok');
  assert.equal(es[1].status, 'completed');
  assert.equal(es[2].status, 'in_progress');
  const same = [tool('b', 'pwd')];
  assert.equal(T.settleRunningTools(same, 5), same, 'nothing running: same array (no re-render)');
});

test('the picked subagent setup shows on the subagent line, with no separate notice row', () => {
  const sub = { kind: 'tool', id: 's', title: 'subagent_fast', status: 'in_progress', output: '', rawInput: { description: 'Sum it up' }, at: 0, subLabel: 'openai/gpt-x · effort low' };
  const r = T.createTranscriptRenderer((e, w, t) => entryLines(e, w, t, { showThinking: false }))([sub], { width: 100, tick: 0, now: 1000, expanded: new Set(), subagentModel: 'parent/model' });
  const text = r.lines.map(plain).join('\n');
  assert.match(text, /Subagent running: "Sum it up" · Working \(openai\/gpt-x · effort low\)/);
  const same = { ...sub, subLabel: 'same model as you · effort high' };
  const t2 = T.createTranscriptRenderer(() => [])([same], { width: 100, tick: 0, now: 1000, expanded: new Set(), subagentModel: 'parent/model' }).lines.map(plain).join('\n');
  assert.match(t2, /Working \(parent\/model · effort high\)/);
});

test('the harness no longer posts a "subagent via" notice', async () => {
  const fs = await import('node:fs');
  const src = fs.readFileSync(new URL('../dist/harness.js', import.meta.url), 'utf8');
  assert.doesNotMatch(src, /emit\('notice', `subagent via/);
  assert.match(src, /emit\('subagentPick'/);
});

test('a command description that starts with a run verb does not read "Ran run …"', () => {
  const d = (description) => ({ kind: 'tool', id: 'x', title: 'bash', status: 'completed', output: '', rawInput: { command: 'seq 1 40', description } });
  assert.equal(T.groupSummary([d('Run seq 1 to 40')]), 'Ran seq 1 to 40');
  assert.equal(T.groupSummary([d('Running the tests')]), 'Ran the tests');
  assert.equal(T.groupSummary([d('List files')]), 'Ran list files');
  assert.equal(T.groupSummary([d('Runtime check')]), 'Ran runtime check');
});

test('a call the session log showed first takes the live status and start time', () => {
  const logged = T.entriesFromLog([{ role: 'tool', id: 'm1', callId: 's1', toolName: 'subagent', text: '{"description":"x"}', seq: 1 }], []);
  assert.equal(logged[0].status, 'completed');
  assert.equal(logged[0].at, undefined);
  const es = T.applyToolCall(logged, { kind: 'tool', id: 's1', title: 'subagent', status: 'in_progress', output: '', rawInput: { description: 'x' }, at: 1000 });
  assert.equal(es.length, 1);
  assert.equal(es[0].status, 'in_progress');
  assert.equal(es[0].at, 1000);
});

test('a reply the log showed before its chunks streamed is one row', () => {
  const user = { kind: 'user', text: 'go', at: 1 };
  const logCopy = { kind: 'assistant', text: 'All done here.', open: false };
  // The stream starts the same reply: the log copy goes at once.
  let es = T.dropLogEchoes([user, logCopy, { kind: 'assistant', text: 'All do', open: true, at: 5 }]);
  assert.deepEqual(es.map((e) => e.text), ['go', 'All do']);
  // A finished streamed reply drops an identical log copy too.
  es = T.dropLogEchoes([user, logCopy, { kind: 'assistant', text: 'All done here.', open: false, at: 5 }]);
  assert.equal(es.filter((e) => e.kind === 'assistant').length, 1);
  // Different text, or a copy from before the last prompt, stays.
  const keep = [logCopy, user, { kind: 'assistant', text: 'Other', open: false }, { kind: 'assistant', text: 'All done here.', open: false, at: 5 }];
  assert.equal(T.dropLogEchoes(keep), keep);
});

test('sending anything (a prompt or a /command) brings the chat back to the bottom', async () => {
  const fs = await import('node:fs');
  const src = fs.readFileSync(new URL('../src/tui/App.tsx', import.meta.url), 'utf8');
  const submit = src.slice(src.indexOf('const submit = useCallback'));
  const follow = submit.indexOf('scrollChat((s) => toBottom(s))');
  assert.ok(follow > 0 && follow < submit.indexOf("raw.startsWith('/')"), 'submit follows the bottom before running a /command');
});
