export const T0 = new Date(2026, 9, 24, 13, 27, 0).getTime();
export function fixture() {
  const t = (s) => T0 + s * 1000;
  const bash = (id, command, description, output, s, status = 'completed') => ({ kind: 'tool', id, title: 'bash', toolKind: 'other', status, output, rawInput: { command, description }, at: t(s), endAt: t(s + 1) });
  return [
    { kind: 'user', text: 'Run ls src, git log, wc, then read package.json and summarize.', at: t(0) },
    { kind: 'thought', text: 'I should run the commands one at a time.', open: false, at: t(2.3), ms: 2300 },
    bash('c1', 'ls src', 'List src', 'a.ts\nb.ts\ncli.ts\nconfig.ts\ndiff.ts\nharness.ts\nmodels.ts', 3),
    bash('c2', 'git log --oneline -3', 'Show recent commits', 'abc123 init\ndef456 more', 5),
    bash('c3', 'wc -l src/*.ts | tail -1', 'Count lines', '  12034 total', 7),
    { kind: 'tool', id: 'r1', title: 'read', status: 'completed', output: '{\n "name": "bs"\n}', rawInput: { file_path: '/p/package.json' }, at: t(9) },
    { kind: 'tool', id: 's1', title: 'subagent', status: 'completed', output: '{"kind":"activation","subagentId":"sa_42"}', rawInput: { description: 'Audit the parser', prompt: 'Look at the parser', model: 'poolside/laguna-s-2.1:free' }, at: t(10), subEnd: t(10 + 759), subOk: true, subText: 'Parser is fine.' },
    { kind: 'tool', id: 's2', title: 'subagent', status: 'completed', output: '{"kind":"activation","subagentId":"sa_43"}', rawInput: { description: 'Write the tests', prompt: 'tests' }, at: t(12) },
    { kind: 'status', text: 'Context 80% full. Compacting…', at: t(13) },
    { kind: 'assistant', text: 'This is **BS**, a coding TUI. It runs `bscode` over ACP.', open: false, at: t(14) },
  ];
}
