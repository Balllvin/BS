// Round 20: transcript rendering like a modern coding TUI. Tool runs fold into one dim diamond line
// ("Ran 3 commands"), thoughts into "Thought for 2.3s", subagents into "Subagent completed in …".
// Snapshots live in test/fixtures/r20-*.txt; UPDATE_SNAPSHOTS=1 rewrites them.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { existsSync, readFileSync, writeFileSync } from 'node:fs';
import { join, dirname } from 'node:path';
import { fileURLToPath } from 'node:url';

const here = dirname(fileURLToPath(import.meta.url));
const tr = await import('../dist/tui/transcript.js');
const lines = await import('../dist/tui/lines.js');
const { fixture, T0 } = await import('./fixtures/r20-transcript.mjs');

const txt = (l) => l.map((s) => s.t).join('').replace(/\s+$/, '');
const other = (e, w, t) => lines.entryLines(e, w, t, { showThinking: false });
const NOW = T0 + 800000;
const opts = (expanded = []) => ({ width: 90, tick: 0, now: NOW, expanded: new Set(expanded), subagentModel: 'deepseek/deepseek-v4' });

function snap(name, text) {
  const file = join(here, 'fixtures', `r20-${name}.txt`);
  if (process.env.UPDATE_SNAPSHOTS || !existsSync(file)) writeFileSync(file, text);
  assert.equal(text, readFileSync(file, 'utf8'), `snapshot ${name}`);
}

test('R20: collapsed transcript — one diamond line per tool run, thought one-liner, subagent rows, timestamps', () => {
  const out = tr.createTranscriptRenderer(other)(fixture(), opts());
  const text = out.lines.map(txt).join('\n') + '\n';
  snap('collapsed', text);
  assert.match(text, /◆ Thought for 2\.3s/);
  assert.match(text, /◆ Ran 3 commands, read 1 file/);
  assert.match(text, /◆ Subagent completed in 12m39s: "Audit the parser"/);
  assert.match(text, /Subagent running: "Write the tests" · Working \(deepseek\/deepseek-v4\)/);
  assert.match(text, /Context 80% full\. Compacting…/);
  assert.match(text, /❯ Run ls src.*1:27 PM/);
  assert.match(text, /This is BS, a coding TUI\..*1:27 PM/);
  assert.doesNotMatch(text, /\$ ls src/, 'commands hidden while collapsed');
});

test('R20: expanded blocks show `$ cmd` with a short output preview, never raw JSON', () => {
  const out = tr.createTranscriptRenderer(other)(fixture(), opts(['tools:c1', 'thought:1', 'sub:s1']));
  const text = out.lines.map(txt).join('\n') + '\n';
  snap('expanded', text);
  assert.match(text, /• \$ ls src\n {4}⎿ a\.ts/);
  // An opened group shows each command's whole output (v0.2.46), not a preview.
  assert.match(text, /models\.ts/);
  assert.doesNotMatch(text, /more lines/);
  assert.match(text, /• \$ git log --oneline -3/);
  assert.match(text, /• Read \/p\/package\.json/);
  assert.match(text, /I should run the commands one at a time\./);
  assert.match(text, /Parser is fine\./);
  for (const l of text.split('\n')) assert.doesNotMatch(l, /"(command|description|file_path)"\s*:/, `no JSON args: ${l}`);
});

test('R20: a live tool run spins and names the running command; failures are counted in red', () => {
  const es = fixture().slice(0, 4);
  es.push({ kind: 'tool', id: 'c4', title: 'bash', status: 'failed', output: 'boom', rawInput: { command: 'false' } });
  es.push({ kind: 'tool', id: 'c5', title: 'bash', status: 'in_progress', output: '', rawInput: { command: 'npm test', description: 'Run the tests' } });
  const out = tr.createTranscriptRenderer(other)(es, opts());
  const row = out.lines.map(txt).find((l) => l.includes('Ran 4 commands'));
  assert.ok(row, out.lines.map(txt).join('\n'));
  assert.match(row, /^⠋ Ran 4 commands · running the tests · 1 failed$/);
  const failSeg = out.lines.flat().find((s) => s.t === 'failed');
  assert.ok(failSeg.c, 'failed count is colored');
});

test('R20: single tool calls read naturally', () => {
  const one = (title, rawInput) => tr.groupSummary([{ kind: 'tool', id: 'x', title, status: 'completed', output: '', rawInput }]);
  assert.equal(one('bash', { command: 'npm test', description: 'Run the test suite' }), 'Ran the test suite');
  assert.equal(one('bash', { command: 'ls -la' }), 'Ran ls -la');
  assert.equal(one('read', { file_path: 'src/a.ts' }), 'Read src/a.ts');
  assert.equal(one('edit', { file_path: 'src/a.ts' }), 'Edited src/a.ts');
  assert.equal(one('grep', { pattern: 'TODO' }), 'Searched for TODO');
  assert.equal(tr.groupSummary([
    { kind: 'tool', id: 'a', title: 'edit', status: 'completed', output: '', rawInput: { file_path: 'a' } },
    { kind: 'tool', id: 'b', title: 'write', status: 'completed', output: '', rawInput: { file_path: 'b' } },
  ]), 'Edited 2 files');
});

test('R20: header, running-task line, subagents section and footer', () => {
  const es = fixture();
  const out = [
    tr.headerLine({ title: 'Run ls src', branch: 'main', cwd: '~/p', used: 140000, size: 256000, width: 90 }),
    tr.taskLine({ label: 'Implement slice', labelMs: 131000, turnMs: 7380000, tokens: 140000, width: 90, tick: 0 }),
    ...tr.subagentSection(tr.runningSubagents(es, 'deepseek/deepseek-v4'), true, 90, NOW, 0),
    tr.footerLine({ hints: [['Shift+Tab', 'mode'], ['Ctrl+E', 'expand'], ['Esc', 'stop']], model: 'poolside/laguna-s-2.1:free', effort: 'high', mode: 'auto', width: 90 }),
  ];
  for (const l of out) assert.equal(l.reduce((a, s) => a + s.t.length, 0) <= 92, true);
  const text = out.map(txt).join('\n') + '\n';
  snap('chrome', text);
  assert.match(text, /BS {2}Run ls src {2}⎇ main ~\/p +ctx 140K \/ 256K │ \[Dashboard\]/);
  assert.match(text, /↳ ⠋ Implement slice 2m11s +2h3m ↓140k \[stop\]/);
  assert.match(text, /▾ Subagents 1\n {2}:: ⠋ Subagent Write the tests · Working +deepseek\/deepseek-v4 13m8s/);
  assert.match(text, /Shift\+Tab:mode │ Ctrl\+E:expand │ Esc:stop +poolside\/laguna-s-2\.1:free · high · auto/);
  assert.deepEqual(tr.subagentSection(tr.runningSubagents(es), false, 90, NOW, 0).map(txt), ['▸ Subagents 1']);
});

test('R20: expand/collapse API — spans map rows back to blocks, toggle flips one id', () => {
  const render = tr.createTranscriptRenderer(other);
  const a = render(fixture(), opts());
  const row = a.lines.findIndex((l) => txt(l).includes('Ran 3 commands'));
  const span = tr.blockAtLine(a.spans, row);
  assert.equal(span.id, 'tools:c1');
  assert.equal(span.toggle, true);
  const ex = tr.toggleBlock(new Set(), span.id);
  const b = render(fixture(), { ...opts(), expanded: ex });
  assert.ok(b.lines.length > a.lines.length + 8);
  assert.equal(tr.toggleBlock(ex, span.id).size, 0);
  assert.equal(tr.lastToggleable(a.spans).id, 'sub:s2');
  assert.equal(tr.blockAtLine(a.spans, 9999), undefined);
});

test('R20: session-log sync — tool calls already on screen are not added again; new ones merge call + result, no JSON', () => {
  const shown = [{ kind: 'tool', id: 'call_1', title: 'bash', status: 'completed', output: 'a.ts', rawInput: { command: 'ls' } }];
  const log = [
    { id: 'call_1', seq: 1, role: 'tool', text: '', toolName: 'bash', callId: 'call_1' },
    { id: 'call_1', seq: 2, role: 'tool', text: '{"command":"ls"}', toolName: 'bash', callId: 'call_1' },
    { id: 'call_1:result', seq: 3, role: 'tool', text: 'a.ts', toolName: 'result', callId: 'call_1' },
    { id: 'call_2', seq: 4, role: 'tool', text: '', toolName: 'bash', callId: 'call_2' },
    { id: 'call_2', seq: 5, role: 'tool', text: '{"command":"git status","description":"Check status"}', toolName: 'bash', callId: 'call_2' },
    { id: 'call_2:result', seq: 6, role: 'tool', text: 'clean', toolName: 'result', callId: 'call_2' },
  ];
  const add = tr.entriesFromLog(log, shown);
  assert.equal(add.length, 1, JSON.stringify(add));
  assert.deepEqual({ id: add[0].id, title: add[0].title, status: add[0].status, output: add[0].output, raw: add[0].rawInput },
    { id: 'call_2', title: 'bash', status: 'completed', output: 'clean', raw: { command: 'git status', description: 'Check status' } });
  const text = tr.createTranscriptRenderer(other)([...shown, ...add], opts(['tools:call_1'])).lines.map(txt).join('\n');
  assert.match(text, /◆ Ran 2 commands/);
  assert.doesNotMatch(text, /\{"command"/);
  assert.doesNotMatch(text, /⠋/, 'nothing spins forever');
});

test('R20: "Background subagent <id> finished" settles the subagent row instead of showing as a prompt', () => {
  const es = [{ kind: 'tool', id: 't1', title: 'subagent', status: 'completed', output: '{"kind":"activation","subagentId":"sa_9"}', rawInput: { description: 'Fix the bug' }, at: T0 }];
  assert.equal(tr.settleSubagent(es, 'hello there', T0 + 1000), undefined);
  const done = tr.settleSubagent(es, 'Background subagent sa_9 finished.\nAll good.', T0 + 52000);
  assert.equal(done.length, 1);
  assert.equal(done[0].subEnd, T0 + 52000);
  const text = tr.createTranscriptRenderer(other)(done, opts()).lines.map(txt).join('\n');
  assert.equal(text, '◆ Subagent completed in 52s: "Fix the bug"');
  assert.equal(tr.runningSubagents(done).length, 0);
});

test('R20: settle notices that only reach the session log close the subagent row (by child id only)', async () => {
  const sync = await import('../dist/sync.js');
  const id = 'd91b07e7-8871-42c0-bdff-05d25b624ac0';
  const events = [
    { type: 'user/message', seq: 67, time: T0 + 6000, data: { content: [{ type: 'text', text: `Agent ${id} sent a message: ` }, { type: 'text', text: 'theme.ts defines the palette.' }], source: { kind: 'agent-message', senderSessionId: id } } },
    { type: 'user/message', seq: 76, time: T0 + 11000, data: { content: [{ type: 'text', text: `Background subagent ${id} failed before it finished.` }], source: { kind: 'subagent-settled', summary: `Background subagent ${id} failed before it finished.`, senderSessionId: id } } },
  ];
  const settles = sync.settlesOf(events);
  assert.deepEqual(settles, [{ childId: id, ok: false, at: T0 + 11000, text: 'theme.ts defines the palette.' }]);
  assert.equal(sync.messagesOf(events).length, 0, 'settles never show as prompts');
  const other2 = { kind: 'tool', id: 't2', title: 'subagent', status: 'completed', output: 'started subagent 11111111-2222-3333-4444-555555555555', rawInput: { description: 'Other' }, at: T0 };
  const es = [{ kind: 'tool', id: 't1', title: 'subagent', status: 'completed', output: `started subagent ${id}`, rawInput: { description: 'Summarize the theme file' }, at: T0 }, other2];
  const done = tr.applySettles(es, settles);
  assert.equal(done[0].subEnd, T0 + 11000);
  assert.equal(done[1], other2, 'an unrelated subagent is untouched');
  assert.equal(tr.applySettles(done, settles), done, 'a repeat pull changes nothing');
  const text = tr.createTranscriptRenderer(other)([done[0]], opts()).lines.map(txt).join('\n');
  assert.equal(text, '◆ Subagent failed after 11s: "Summarize the theme file"');
  assert.equal(tr.runningSubagents(done).length, 1);
});

test('R20: formatting helpers', () => {
  assert.equal(tr.fmtDuration(2345), '2.3s');
  assert.equal(tr.fmtDuration(52000), '52s');
  assert.equal(tr.fmtDuration(759000), '12m39s');
  assert.equal(tr.fmtDuration(7380000), '2h3m');
  assert.equal(tr.fmtClock(new Date(2026, 0, 1, 13, 27).getTime()), '1:27 PM');
  assert.equal(tr.fmtClock(new Date(2026, 0, 1, 0, 5).getTime()), '12:05 AM');
  assert.equal(tr.fmtTokens(140123), '140K');
});

test('R20: render cost — finished blocks are memoized, a streaming frame re-renders only the live tail', () => {
  const base = fixture();
  const es = [];
  for (let i = 0; i < 50; i++) es.push(...base.map((e) => (e.kind === 'tool' ? { ...e, id: `${e.id}-${i}` } : { ...e })));
  es.push({ kind: 'assistant', text: 'streaming', open: true, at: T0 });
  const render = tr.createTranscriptRenderer(other);
  let t = performance.now();
  const cold = render(es, opts());
  const coldMs = performance.now() - t;
  const frames = 50;
  t = performance.now();
  let warm;
  let cur = es;
  for (let i = 0; i < frames; i++) {
    cur = [...cur.slice(0, -1), { ...cur[cur.length - 1], text: cur[cur.length - 1].text + ' more words' }];
    warm = render(cur, { ...opts(), tick: i });
  }
  const warmMs = (performance.now() - t) / frames;
  console.log(`# render cost: ${es.length} entries, ${cold.blocks} blocks, ${cold.lines.length} lines; cold ${coldMs.toFixed(2)} ms, streaming frame ${warmMs.toFixed(3)} ms (reused ${warm.reused}/${warm.blocks} blocks)`);
  assert.ok(warm.reused >= warm.blocks - 60, `most blocks reused: ${warm.reused}/${warm.blocks}`);
  assert.ok(warmMs < Math.max(8, coldMs), `streaming frame ${warmMs} ms vs cold ${coldMs} ms`);
});
