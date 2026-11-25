import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

process.env.BS_HOME = mkdtempSync(join(tmpdir(), 'bs-test-'));
const ws = mkdtempSync(join(tmpdir(), 'bs-ws-'));
after(() => { rmSync(process.env.BS_HOME, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); rmSync(ws, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
delete process.env.BS_AGENTS_SKILLS;

const cfg = await import('../dist/config.js');
const modes = await import('../dist/modes.js');
const harness = await import('../dist/harness.js');
const models = await import('../dist/models.js');
const skills = await import('../dist/skills.js');
const diff = await import('../dist/diff.js');
const lines = await import('../dist/tui/lines.js');

const skillCfg = (c, cwd) => harness.buildPatch(c, modes.getMode('agent'), cwd).find((p) => p.id === 'skill-filesystem').config;

test('skills: only BS folders by default, .agents folders are opt-in', () => {
  const base = cfg.effectiveConfig();
  assert.equal(base.agentsSkills, false);
  const off = skillCfg(base, ws);
  assert.equal(off.includeDefaultRoots, false);
  assert.ok(off.customSkillDirs.includes(join(ws, '.bs', 'skills')));
  assert.ok(!off.customSkillDirs.some((d) => d.includes('.agents')));
  const on = skillCfg({ ...base, agentsSkills: true }, ws);
  assert.ok(on.customSkillDirs.some((d) => d.endsWith(join('.agents', 'skills'))));
  process.env.BS_AGENTS_SKILLS = '1';
  assert.equal(cfg.effectiveConfig().agentsSkills, true);
  delete process.env.BS_AGENTS_SKILLS;
});

test('skills: project .bs/skills are listed with source project', () => {
  mkdirSync(join(ws, '.bs', 'skills', 'proj-skill'), { recursive: true });
  writeFileSync(join(ws, '.bs', 'skills', 'proj-skill', 'SKILL.md'), '---\nname: proj-skill\ndescription: test\n---\nbody\n');
  const s = skills.listSkills(ws, false).find((x) => x.name === 'proj-skill');
  assert.equal(s?.source, 'project');
});

const ids = (chain) => chain.map((t) => t.model);

test('fallback chain: an extra provider uses its own list and never falls over to OpenRouter (v0.2.8)', () => {
  const base = cfg.effectiveConfig();
  const local = { ...base, provider: 'local', model: 'm1', providers: { local: { baseURL: 'http://localhost:8000/v1', models: ['m1', 'm2'], fallbackModels: [] } } };
  delete local.fallbackModels;
  assert.deepEqual(ids(models.fallbackChain(local, true)), [], 'no fallback unless configured');
  const explicit = { ...local, providers: { local: { ...local.providers.local, fallbackModels: ['a', 'b'] } } };
  assert.deepEqual(ids(models.fallbackChain(explicit, true)), ['a', 'b']);
  assert.ok(models.fallbackChain(explicit, true).every((t) => t.provider === 'local'));
  assert.ok(models.modelsFor('local', local).some((m) => m.id === 'm2'));
});

test('deepseek runs through OpenRouter: old configs migrate, no DeepSeek key needed', () => {
  assert.deepEqual(cfg.migrateConfig({ provider: 'deepseek', model: 'deepseek-v4-flash' }).provider, 'openrouter');
  assert.equal(cfg.migrateConfig({ provider: 'deepseek', model: 'deepseek-v4-flash' }).model, 'deepseek/deepseek-v4-flash');
  const m = cfg.migrateConfig({ provider: 'custom', custom: { baseURL: 'http://x/v1', models: ['a'] } });
  assert.equal(m.providers.custom.baseURL, 'http://x/v1');
  const or = models.modelsFor('openrouter', cfg.effectiveConfig()).map((x) => x.id);
  assert.ok(or.includes('deepseek/deepseek-v4-flash') && or.includes('deepseek/deepseek-v4.1-flash'));
  assert.equal(cfg.providerNeedsKey('openrouter'), true);
  assert.deepEqual(Object.keys(cfg.loadConfig().providers), []);
});

test('patch loads the bs-bridge plugin and keeps the persona mode-neutral', () => {
  const c = cfg.effectiveConfig();
  const patch = harness.buildPatch(c, modes.getMode('plan'), ws, true);
  // The bridge is one of several inserts (the web plugin comes first when web tools are on), so find it by id.
  const insert = patch.find((p) => p.insert?.some((e) => e.id === 'bs-bridge'));
  const bridge = insert.insert.find((e) => e.id === 'bs-bridge');
  assert.match(bridge.name, /^file:.*harness-plugin\/bs-bridge\.mjs$/);
  assert.equal(patch.find((p) => p.id === 'system-prompt').config.personaSuffix, '');
  const legacy = harness.buildPatch(c, modes.getMode('plan'), ws, false);
  assert.ok(!legacy.some((p) => p.insert?.some((e) => e.id === 'bs-bridge')));
  assert.ok(legacy.find((p) => p.id === 'system-prompt').config.personaSuffix.length > 0);
});

test('planDrop hides the failed turn (prompt, replies, tool results) and keeps context nodes', async () => {
  const { planDrop } = await import('../harness-plugin/bs-bridge.mjs');
  const ev = (seq, type, data = {}) => ({ seq, type, data });
  const events = [
    ev(1, 'turn/start', { turn: 1 }), ev(2, 'user/message', { role: 'user', source: { kind: 'user' } }), ev(3, 'assistant/message'), ev(4, 'turn/end', { turn: 1, reason: { kind: 'completed' } }),
    ev(5, 'turn/start', { turn: 2 }), ev(6, 'user/message', { role: 'user', source: { kind: 'runtime-context' } }), ev(7, 'user/message', { role: 'user', source: { kind: 'user' } }),
    ev(8, 'step/start', { step: 1 }), ev(9, 'assistant/message'), ev(10, 'tool/result'), ev(11, 'step/start', { step: 2 }), ev(12, 'turn/end', { turn: 2, reason: { kind: 'error' } }),
  ];
  const plan = planDrop(events, [2, 3, 6, 7, 9, 10]);
  assert.equal(plan.turn, 2);
  assert.equal(plan.step, 2);
  assert.deepEqual(plan.ranges, [{ start: 7, end: 10, seqs: [7, 9, 10] }]);
  assert.match(planDrop(events.slice(0, 11), [2, 3]).error, /still open/);
  assert.match(planDrop(events.slice(0, 4), [2, 3]).error, /completed/);
  assert.match(planDrop([], []).error, /no turn/);
});

test('diff: line diff, hunks and summary', () => {
  const a = 'one\ntwo\nthree\nfour\n';
  const b = 'one\nTWO\nthree\nfour\nfive\n';
  const v = diff.makeView('f.txt', a, b, false);
  assert.equal(v.added, 2);
  assert.equal(v.removed, 1);
  assert.equal(diff.summary(v), 'Updated f.txt with 2 additions and 1 removal');
  const txt = diff.renderDiffText(v, false);
  assert.match(txt, /-\s*two/);
  assert.match(txt, /\+\s*TWO/);
  assert.equal(diff.summary(diff.makeView('n.txt', undefined ?? '', 'x\ny\n', true)), 'Created n.txt (2 lines)');
});

test('diff: EditTracker snapshots before and diffs after an edit', () => {
  const f = join(ws, 'e.py');
  writeFileSync(f, 'a = 1\nb = 2\n');
  const t = new diff.EditTracker(ws);
  t.start('t1', 'edit', { file_path: f, old_string: 'b = 2', new_string: 'b = 3' });
  writeFileSync(f, 'a = 1\nb = 3\n');
  const v = t.finish('t1');
  assert.ok(v);
  assert.equal(v.added, 1);
  assert.equal(v.removed, 1);
  assert.equal(t.finish('missing'), undefined);
});

test('TUI diff rows are coloured and stale entries are greyed out', () => {
  const v = diff.makeView('f.txt', 'a\n', 'b\n', false);
  const rows = lines.entryLines({ kind: 'tool', id: '1', title: 'edit', status: 'completed', output: '', diff: v }, 80, 0, { showThinking: false });
  const flat = rows.flat();
  assert.ok(flat.some((s) => s.bg && s.t.includes('+')));
  const stale = lines.entryLines({ kind: 'assistant', text: 'hi', open: false, stale: true }, 80, 0, { showThinking: false });
  assert.ok(stale.flat().filter((s) => s.t.trim()).every((s) => s.d));
});

test('splash tips wrap between phrases to fit 80 columns', () => {
  const parts = ['Shift+Tab cycles modes', 'Esc interrupts', 'PgUp/PgDn scrolls', 'end a line with \\ for a newline'];
  for (const w of [76, 86, 50]) {
    const out = lines.flowTips(parts, w);
    assert.ok(out.every((l) => l.length <= w), `fits ${w}`);
    assert.equal(out.join(' · '), parts.join(' · '));
  }
  assert.ok(lines.flowTips(parts, 76).length >= 2);
});

test('markdown keeps indentation inside code fences', async () => {
  const { markdown } = await import('../dist/tui/lines.js');
  const lines = markdown('```python\ndef add(a, b):\n    return a + b\n```', 60, [], []);
  const text = lines.map((l) => l.map((s) => s.t).join(''));
  assert.ok(text.includes('│     return a + b'), text.join('\n'));
});
