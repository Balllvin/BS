// Round 8: ASK asks, confirmed always-approve, variant model switch,
// declines exit 3, clean errors/JSON, BYO key env + vision provider, guards and cosmetics.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const root = mkdtempSync(join(tmpdir(), 'bs-r8-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
delete process.env.BS_MODEL_VARIANT;
const cfgm = await import('../dist/config.js');
const models = await import('../dist/models.js');
const harness = await import('../dist/harness.js');
const modes = await import('../dist/modes.js');
const src = (f) => readFileSync(new URL(`../${f}`, import.meta.url), 'utf8');
const base = () => ({ ...cfgm.DEFAULT_CONFIG, providers: { mock: { baseURL: 'http://127.0.0.1:1/v1', models: ['mock-1'] } } });

test('B15: providers add --key-env NAME is honored', () => {
  const c = { ...base(), providers: { fakebyo: { baseURL: 'http://127.0.0.1:1/v1', models: ['m'], keyEnv: 'R8_MOCKKEY' } } };
  assert.deepEqual(cfgm.keyEnvFor('fakebyo', c), ['BS_FAKEBYO_API_KEY', 'R8_MOCKKEY']);
  delete process.env.R8_MOCKKEY;
  assert.equal(cfgm.resolveKey('fakebyo', c).source, 'none');
  process.env.R8_MOCKKEY = 'dummy';
  const k = cfgm.resolveKey('fakebyo', c);
  assert.equal(k.source, 'env'); assert.equal(k.envName, 'R8_MOCKKEY');
  delete process.env.R8_MOCKKEY;
});

const bridge = await import('../harness-plugin/bs-bridge.mjs');

test('S1: ASK mode asks before file edits and shell commands (bridge categories)', () => {
  assert.equal(bridge.modeAskCategory('write', { file_path: 'a' }), 'edit');
  assert.equal(bridge.modeAskCategory('edit', {}), 'edit');
  assert.equal(bridge.modeAskCategory('str_replace_editor', { command: 'create' }), 'edit');
  assert.equal(bridge.modeAskCategory('str_replace_editor', { command: 'view' }), null);
  assert.equal(bridge.modeAskCategory('bash', { command: 'ls' }), 'shell');
  assert.equal(bridge.modeAskCategory('terminal_send', {}), 'shell');
  assert.equal(bridge.modeAskCategory('read', { file_path: 'a' }), null);
  assert.equal(bridge.modeAskCategory('subagent', {}), null);
  assert.equal(bridge.editPreview('write', { content: 'a\nb\n' }), 'a\nb');
  assert.match(bridge.editPreview('edit', { old_string: 'x', new_string: 'y' }), /^- x\n\+ y$/);
});

test('S1: the bridge gets the BS mode at boot and on every switch; AUTO is not ASK', () => {
  for (const id of ['ask', 'auto']) {
    const p = harness.buildPatch(base(), modes.getMode(id), root, true);
    const b = JSON.stringify(p).match(/"bsMode":"([a-z-]+)"/);
    assert.equal(b?.[1], id);
  }
  const h = src('src/harness.ts');
  assert.match(h, /set-mode', \{[^}]*bsMode: mode\.id/);
  assert.match(h, /call\('always', \{ category: kind \}\)/, '"a" remembers the category for the session');
  assert.match(h, /BS_ALWAYS/);
  assert.match(src("harness-plugin/bs-bridge.mjs"), /const cat = bsAsk/);
});

test('B3: reject-mode declines reach the headless exit code; completed sessions are kept', () => {
  const h = src('src/harness.ts');
  assert.match(h, /this\.emit\('declined'/);
  const c = src('src/cli.ts');
  assert.match(c, /h\.on\('declined'/);
  assert.match(c, /!resumeId && !completed/);
  assert.match(h, /stdin\?\.end\(\)|stdin\.end\(\)/, 'stop() lets the harness flush turn/end before SIGTERM');
});

test('S2: every entry into always-approve is confirmed, No preselected, buffered keys ignored', () => {
  const a = src('src/tui/App.tsx');
  const sw = a.slice(a.indexOf('const switchMode = useCallback'), a.indexOf('const switchModel = useCallback'));
  assert.match(sw, /const danger = m\.id === 'always-approve'/);
  assert.match(sw, /type: 'picker', index: 0, armAt: armAt\(\)/);
  assert.ok(sw.indexOf("value: 'no'") < sw.indexOf("value: 'yes'"), 'No is the first (preselected) row');
  // All entries route through switchMode.
  assert.match(a, /toggleMode = useCallback\([^]*?switchMode\(/);
  assert.match(a, /key\.tab && key\.shift\)[^]*?switchMode\(n, after\)/);
  assert.match(a, /case '\/mode': return arg \? void switchMode\(arg\)/);
  assert.match(a, /onPick: \(v\) => \{ setModal\(null\); if \(v !== cfg\.mode\) void switchMode\(v\)/);
  // A saved choice is restored on open. There is no second confirmation dialog.
  assert.doesNotMatch(a, /No, start in ASK/);
  assert.doesNotMatch(a, /applyMode\('always-approve'\)/);
});

test('B2: switching to a model the backend does not know (paid + variant) restarts; a failed switch reverts', async () => {
  const cfg = { ...base(), provider: 'openrouter', model: 'google/gemma-4-31b-it:free', modelVariant: 'nitro' };
  const reg = harness.registeredModels(cfg);
  assert.ok(reg.has(harness.modelKey('openrouter', 'deepseek/deepseek-v4-pro')));
  assert.ok(!reg.has(harness.modelKey('openrouter', 'deepseek/deepseek-v4-pro:nitro')), 'the variant id of an unselected paid model is not registered');
  assert.ok(harness.registeredModels({ ...cfg, model: 'deepseek/deepseek-v4-pro' }).has(harness.modelKey('openrouter', 'deepseek/deepseek-v4-pro:nitro')));
  // Unknown id: restart instead of an in-place "unknown model option".
  const h = new harness.Harness({ ...cfg }, root);
  h.conn = { setSessionConfigOption: async () => { throw new Error('unknown model option'); } };
  h.sessionId = 's'; h.registered = reg;
  let restarts = 0; h.restart = async () => { restarts++; };
  await h.setModel('openrouter', 'deepseek/deepseek-v4-pro');
  assert.equal(restarts, 1); assert.equal(h.cfg.model, 'deepseek/deepseek-v4-pro');
  // Restart fails: cfg goes back to the old model, the backend is restarted on it, the error surfaces.
  const h2 = new harness.Harness({ ...cfg }, root);
  h2.conn = {}; h2.sessionId = 's'; h2.registered = reg;
  // (0.2.10: the revert is handed to restart(), which applies it and resumes on the old model.)
  const seen = []; h2.restart = async (_m, o) => { seen.push(h2.cfg.model); o.revert(); seen.push(h2.cfg.model); throw new Error('boom'); };
  await assert.rejects(h2.setModel('openrouter', 'deepseek/deepseek-v4-pro'), /boom/);
  assert.deepEqual(seen, ['deepseek/deepseek-v4-pro', 'google/gemma-4-31b-it:free']);
  assert.equal(h2.cfg.model, 'google/gemma-4-31b-it:free');
  // In-place failure (a registered id, no variant) leaves cfg alone and never restarts.
  const c3 = { ...cfg, modelVariant: '' };
  const h3 = new harness.Harness({ ...c3 }, root);
  h3.conn = { setSessionConfigOption: async () => { throw new Error('nope'); } }; h3.sessionId = 's'; h3.registered = harness.registeredModels(c3);
  h3.restart = async () => { throw new Error('should not restart'); };
  await assert.rejects(h3.setModel('openrouter', 'deepseek/deepseek-v4-pro'), /nope/);
  assert.equal(h3.cfg.model, 'google/gemma-4-31b-it:free');
  const a = src('src/tui/App.tsx');
  const sw = a.slice(a.indexOf('const switchModel = useCallback'), a.indexOf('const restartWithKeys = useCallback'));
  assert.match(sw, /setCfg\(prev\);\s*persist\(prev\);/, 'the status bar and settings go back on failure');
  assert.match(sw, /still on \$\{was\.model\}/);
});

test('B4: backend restarts are serialized (two quick setting changes no longer drop the connection)', async () => {
  const h = new harness.Harness({ ...base() }, root);
  const log = [];
  let live = 0;
  h.stop = async () => { log.push('stop'); await new Promise((r) => setTimeout(r, 20)); };
  h.start = async () => { live++; assert.equal(live, 1, 'no overlapping start'); log.push('start'); await new Promise((r) => setTimeout(r, 30)); live--; };
  await Promise.all([h.restart(), h.restart()]);
  assert.deepEqual(log, ['stop', 'start', 'stop', 'start']);
  // A failed restart does not wedge the queue.
  let n = 0; h.start = async () => { if (n++ === 0) throw new Error('x'); };
  await assert.rejects(h.restart(), /x/);
  await h.restart();
  assert.match(src('src/tui/App.tsx'), /backend restarted for \$\{def\.key\}; session resumed/);
});

test('B5: options mode offers only the option tools (no generic subagent)', async () => {
  const subs = await import('../dist/subagents.js');
  const c = { ...base(), provider: 'openrouter', model: 'deepseek/deepseek-v4-pro', subagentModel: { mode: 'options', options: [{ name: 'cheap', model: 'google/gemma-4-31b-it:free', note: 'grep' }] } };
  assert.deepEqual(subs.subagentPlan(c).tools.map((t) => t.toolName), ['subagent_cheap']);
  const e = { ...base(), provider: 'openrouter', model: 'deepseek/deepseek-v4-pro', subagentEffort: { mode: 'options', options: [{ name: 'deep', effort: 'high', note: 'hard' }] } };
  assert.deepEqual(subs.subagentPlan(e).tools.map((t) => t.toolName), ['subagent_deep']);
  assert.deepEqual(subs.subagentPlan(base()).tools.map((t) => t.toolName), ['subagent'], 'inherit keeps the plain tool');
  const p = harness.buildPatch(c, modes.getMode('ask'), root, true);
  assert.equal(p.find((x) => x.id === 'tool-subagent').config.toolName, 'subagent_cheap');
});

test('B6: vision_model carries its provider; a bare id never pairs with the selected provider', () => {
  const c = { ...base(), provider: 'mock', model: 'mock-1', visionModel: 'google/gemma-4-26b-a4b-it:free' };
  assert.deepEqual(models.visionTarget(c), { provider: 'openrouter', model: 'google/gemma-4-26b-a4b-it:free' });
  assert.equal(models.imageSupport('mock', 'google/gemma-4-26b-a4b-it:free', c), 'unknown', 'unlisted on mock provider');
  const c2 = { ...c, providers: { mock: { baseURL: 'http://x/v1', models: ['mock-1'], vision: ['mock-vl'] } }, visionModel: 'mock-vl', provider: 'openrouter' };
  assert.deepEqual(models.visionTarget(c2), { provider: 'mock', model: 'mock-vl' });
  cfgm.applySetting(c2, 'vision_model', 'mock-vl');
  assert.equal(c2.visionModel, 'mock:mock-vl');
  assert.throws(() => cfgm.applySetting(c2, 'vision_model', 'nosuch:thing'), /no provider named nosuch/);
  assert.match(src('src/cli.ts'), /requested_model: req\.model/);
});

test('B8/B11/B14: error codes, chain summary, never null model, no session id for unsaved runs', () => {
  assert.equal(harness.errorCode('402: {"error":{"message":"Insufficient credits"}}'), 'PAYMENT_REQUIRED');
  assert.equal(harness.errorCode('HTTP 429: rate-limited'), 'RATE_LIMITED');
  assert.equal(harness.errorCode('HTTP 404: No endpoints found for x'), 'MODEL_NOT_FOUND');
  const h = src('src/harness.ts'); const cli = src('src/cli.ts');
  assert.match(h, /all \$\{this\.attempts\.length\} models failed/);
  assert.match(h, /'ALL_MODELS_FAILED'/);
  assert.match(cli, /session_id: h\.sessionId \?\? null/);
  assert.match(cli, /model: req\.model, requested_model: req\.model/);
  assert.match(cli, /requested_model: req\.model, fallback: fellBack/);
});

test('extra: a paid 402 never falls back to free models unless the user lists fallbacks', () => {
  for (const variant of [undefined, 'nitro']) {
    const c = { ...cfgm.DEFAULT_CONFIG, provider: 'openrouter', model: 'deepseek/deepseek-v4-flash', modelVariant: variant, providers: {} };
    delete c.fallbackModels;
    assert.deepEqual(models.fallbackChain(c, true), [], `no implicit chain (variant ${variant})`);
  }
  const u = { ...cfgm.DEFAULT_CONFIG, provider: 'openrouter', model: 'deepseek/deepseek-v4-flash', providers: {}, fallbackModels: ['google/gemma-4-31b-it:free'] };
  assert.deepEqual(models.fallbackChain(u, true).map((t) => t.model), ['google/gemma-4-31b-it:free'], 'the user list is honoured');
  const f = { ...cfgm.DEFAULT_CONFIG, provider: 'openrouter', model: 'google/gemma-4-31b-it:free', providers: {} };
  delete f.fallbackModels;
  assert.ok(models.fallbackChain(f, true).length > 0, 'free models keep the default free chain');
});

test('B12: headless tool failures name the tool and reason; plain non-zero exits stay quiet', async () => {
  const cli = harness;
  assert.equal(cli.toolFailLine('read', [{ type: 'content', content: { type: 'text', text: 'Error: cannot read "/x": not found' } }]), '✗ read failed: cannot read "/x": not found');
  assert.equal(cli.toolFailLine('bash', [{ type: 'content', content: { type: 'text', text: '(no output)\n[exit code: 1]' } }]), '');
  assert.equal(cli.toolFailLine('edit', undefined), '✗ edit failed');
});

test('B13: narration from separate steps is not glued; variant notices say what happens', () => {
  assert.match(src('src/cli.ts'), /stepBreak && answer && !\/\\s\$\/\.test\(answer\) \? '\\n\\n'/);
  assert.match(models.variantSkipped('fakebyo', 'm', 'nitro'), /not used: .*OpenRouter routing option.*sending m as is/);
  assert.match(models.variantSkipped('openrouter', 'google/gemma-4-31b-it:free', 'floor'), /not used: .*:free model/);
  assert.equal(models.variantSkipped('openrouter', 'deepseek/deepseek-v4-pro', 'nitro'), '');
});

test('B9: max_steps / max_repeat_tool_calls stop a runaway turn; kill never leaves a 0-turn session', () => {
  assert.equal(cfgm.DEFAULT_CONFIG.maxSteps, 0);
  assert.equal(cfgm.DEFAULT_CONFIG.maxRepeatToolCalls, 0);
  const run = (cfg, calls) => {
    const h = new harness.Harness({ ...base(), ...cfg }, root);
    let cancelled = 0; const notes = [];
    h.cancel = async () => { cancelled++; };
    h.on('notice', (m) => notes.push(m));
    for (const c of calls) h.guardStep(c);
    return { h, cancelled, notes };
  };
  const same = Array.from({ length: 6 }, () => ({ title: 'bash', rawInput: { command: 'echo again' } }));
  let r = run({ maxSteps: 200, maxRepeatToolCalls: 5 }, same);
  assert.equal(r.h.guardStop?.code, 'REPEATED_TOOL_CALL'); assert.equal(r.cancelled, 1, 'cancel once');
  r = run({ maxSteps: 3, maxRepeatToolCalls: 0 }, Array.from({ length: 5 }, (_, i) => ({ title: 'bash', rawInput: { command: `echo ${i}` } })));
  assert.equal(r.h.guardStop?.code, 'MAX_STEPS');
  r = run({ maxSteps: 0, maxRepeatToolCalls: 0 }, same.concat(same));
  assert.equal(r.h.guardStop, undefined, '0 turns both guards off');
  r = run({ maxSteps: 200, maxRepeatToolCalls: 5 }, [1, 2, 1, 2, 1, 2, 1, 2].map((i) => ({ title: 'bash', rawInput: { command: `echo ${i}` } })));
  assert.equal(r.h.guardStop, undefined, 'alternating calls are not "repeated"');
  const c = src('src/cli.ts');
  for (const s of ['SIGINT', 'SIGTERM', 'SIGHUP']) assert.match(c, new RegExp(`'${s}'`));
  assert.match(c, /noteSession\(h\.sessionId\)/);
  assert.match(c, /code: 'INTERRUPTED'/);
  assert.match(c, /process\.on\('SIGTERM', onTuiSignal\)/, 'the TUI quits cleanly on SIGTERM too');
  assert.match(src('src/tui/App.tsx'), /__bsQuit = quit/);
});

test('B16: a reasoning effort the model cannot take is reported, not dropped silently', async () => {
  const h = new harness.Harness({ ...base(), model: 'mock-1', provider: 'mock' }, root);
  const notes = []; h.on('notice', (m, lvl) => notes.push([m, lvl]));
  h.configOptions = [];
  assert.equal(await h.applyEffortOrSay('high'), false);
  assert.match(notes[0][0], /reasoning effort high ignored: mock-1 takes no reasoning effort .*; sending no effort/);
  // Declared with two levels: only those are taken.
  const c2 = { ...base(), model: 'mock-1', provider: 'mock' };
  c2.providers = { ...c2.providers, mock: { ...c2.providers.mock, reasoning: ['mock-1'], reasoningLevels: { 'mock-1': ['low', 'high'] } } };
  const h2 = new harness.Harness(c2, root);
  h2.on('notice', (m, lvl) => notes.push([m, lvl]));
  assert.equal(await h2.applyEffortOrSay('max'), false);
  assert.match(notes[1][0], /takes low \| high/);
  await assert.rejects(h2.setEffort('medium'), /reasoning effort medium not available: mock-1 .*takes low \| high/);
  assert.equal(await h2.applyEffortOrSay('high'), true);
  assert.equal(await h2.applyEffortOrSay('default'), true); assert.equal(notes.length, 2);
});

test('B17: subagent model ids are validated (set refuses, a bad project file is ignored and reported)', () => {
  const cfg = { ...base(), provider: 'openrouter', model: 'openrouter/free' };
  assert.match(cfgm.subagentRefProblem('nosuch:x', cfg).error, /unknown provider "nosuch"/);
  assert.match(cfgm.subagentRefProblem('deepseek-v4-flash', cfg).error, /not an OpenRouter model id/);
  assert.deepEqual(cfgm.subagentRefProblem('deepseek/deepseek-v4-flash:nitro', cfg), {});
  assert.deepEqual(cfgm.subagentRefProblem('mock:mock-1', cfg), {});
  // 0.2.10 (B28): outside a known list is refused; with no list it warns.
  assert.match(cfgm.subagentRefProblem('mock:other', cfg).error, /mock has no model other/);
  assert.match(cfgm.subagentRefProblem('mock:other', { ...cfg, providers: { ...cfg.providers, mock: { ...cfg.providers.mock, models: [] } } }).warn, /no model list/);
  assert.throws(() => cfgm.applySetting({ ...cfg }, 'subagent_model', 'nosuch:x'), /unknown provider/);
  assert.throws(() => cfgm.applySetting({ ...cfg }, 'subagent_model_options', 'a=nosuch:x|n'), /unknown provider/);
  const proj = mkdtempSync(join(root, 'p17-'));
  mkdirSync(join(proj, '.git')); mkdirSync(join(proj, '.bs'));
  writeFileSync(join(proj, '.bs', 'config.json'), JSON.stringify({ subagentModel: { mode: 'fixed', model: 'nosuch:x' } }));
  const eff = cfgm.withProject(cfg, proj);
  assert.equal(eff.subagentModel.mode, 'inherit', 'the user setting stays');
  assert.match(cfgm.projectWarningsOf(eff)[0], /project subagent_model ignored: nosuch:x/);
});

test('B18: the first project config write adds .bs/.gitignore and says whether to commit it', () => {
  const proj = mkdtempSync(join(root, 'p18-'));
  mkdirSync(join(proj, '.git'));
  const file = join(proj, '.bs', 'config.json');
  const note = cfgm.saveProjectConfig(file, { fallbackModels: [] });
  assert.match(note, /commit it to share these settings[^]*\.gitignore to keep them to yourself/);
  assert.match(readFileSync(join(proj, '.bs', '.gitignore'), 'utf8'), /^\*\.tmp$/m);
  assert.equal(cfgm.saveProjectConfig(file, { fallbackModels: ['a/b'] }), undefined, 'only the first write notes');
});

test('B10: stale nemotron-3-super is gone; models --check flags built-in ids missing from the live list', () => {
  assert.ok(!models.OPENROUTER_CURATED.some((m) => m.id === 'nvidia/nemotron-3-super-120b-a12b:free'));
  assert.ok(!cfgm.DEFAULT_FREE_CHAIN.includes('nvidia/nemotron-3-super-120b-a12b:free'));
  const live = models.OPENROUTER_CURATED.map((m) => ({ id: m.id, context: 1, vision: false, tools: true, free: true }));
  assert.deepEqual(models.curatedProblems(live, cfgm.DEFAULT_FREE_CHAIN), []);
  const gone = models.curatedProblems(live.slice(1).map((m, i) => (i === 0 ? { ...m, tools: false } : m)), cfgm.DEFAULT_FREE_CHAIN);
  assert.deepEqual(gone.map((g) => g.problem), ["not on OpenRouter's live list", 'no tool calling on the live list']);
  assert.match(src('src/cli.ts'), /if \(f\.check\) \{/);
});

test('B1: a manifest mismatch points at the clean install.sh reinstall (same prefix)', async () => {
  const up = await import('../dist/update.js');
  const h = up.reinstallHint('v0.2.9', '/opt/x/lib/node_modules/bscode');
  assert.match(h, /releases\/download\/v0\.2\.9\/install\.sh \| BSCODE_VERSION=0\.2\.9 BSCODE_PREFIX=\/opt\/x sh/);
  assert.match(h, /gh release download v0\.2\.9 -R \S+ -p install\.sh/);
  assert.match(up.reinstallHint(), /releases\/latest\/download\/install\.sh \| (BSCODE_PREFIX=\S+ )?sh/);
  const s = src('src/update.ts');
  assert.match(s, /do not match the release manifest\|npm ci failed\|npm install failed\|smoke test failed\/\.test\(msg\)\) log\(reinstallHint/);
  assert.match(s, /if \(!r\.ok\) log\(reinstallHint/);
  assert.match(src('README.md'), /### Clean reinstall/);
});

test('B7: a new-file write never says "No changes"; a same-content rewrite says so plainly', async () => {
  const { EditTracker, summary } = await import('../dist/diff.js');
  const dir = mkdtempSync(join(root, 'b7-'));
  const t = new EditTracker(dir);
  // The write lands before the tool_call snapshot (the race): before == after, file born just now.
  writeFileSync(join(dir, 'n.txt'), 'a\nb\n');
  t.start('1', 'write', { file_path: 'n.txt', content: 'a\nb\n' });
  assert.equal(summary(t.finish('1')), 'Created n.txt (2 lines)');
  // The same content again: not "Created" a second time, not "No changes to".
  t.start('2', 'write', { file_path: 'n.txt', content: 'a\nb\n' });
  assert.equal(summary(t.finish('2')), 'Wrote n.txt (2 lines, content unchanged)');
  assert.equal(models.targetCost({ provider: 'openrouter', model: 'x/y:free' }), 'free');
  assert.equal(models.targetCost({ provider: 'openrouter', model: 'x/y' }), 'paid');
  assert.equal(models.targetCost({ provider: 'mybyo', model: 'y' }), 'your key');
});

test('B7: local git commands are not labelled as needing network', async () => {
  const g = await import('../harness-plugin/shell-guard.mjs');
  for (const c of ['git branch -a && git remote -v && git status', 'git remote', 'git remote show -n origin', 'git submodule status', 'git archive HEAD -o x.tar', 'git log --oneline'])
    assert.equal(g.needsNetwork(c), false, c);
  for (const c of ['git fetch', 'git remote update', 'git remote show origin', 'git submodule update --init', 'git archive --remote=x HEAD', 'git push'])
    assert.equal(g.needsNetwork(c), true, c);
});

test('B7: TUI cosmetics are in the source (hint, /help indent, /variant, image dialog)', () => {
  assert.match(src('src/tui/lines.ts'), /ctrl\+e to show/);
  const app = src('src/tui/App.tsx');
  assert.match(app, /\$\{targetCost\(t\)\} · then back to your model/);
  assert.doesNotMatch(app, /turnthen/);
  assert.match(app, /skip = cfg\.modelVariant \? variantSkipped/);
  assert.match(app, /\^ \{2\}\\S\.\*\\s\$/);
});

test('Extras: BYO live list per provider + reasoning labels', async () => {
  const p = await import('../dist/providers.js');
  const { createServer } = await import('node:http');
  const srv = createServer((q, r) => { r.setHeader('content-type', 'application/json'); r.end(JSON.stringify({ data: [{ id: 'm-think', supported_parameters: ['tools', 'reasoning'] }, { id: 'm-plain', supported_parameters: ['tools'] }, { id: 'm-vl', architecture: { input_modalities: ['text', 'image'] } }] })); });
  await new Promise((ok) => srv.listen(0, '127.0.0.1', ok));
  try {
    const list = await p.listEndpointModelInfo(`http://127.0.0.1:${srv.address().port}/v1`);
    assert.deepEqual(list, [{ id: 'm-think', reasoning: true }, { id: 'm-plain' }, { id: 'm-vl', vision: true }]);
  } finally { srv.close(); }
  const c = { ...base(), providers: { byo: { baseURL: 'http://x/v1', models: ['o3-mini', 'marked', 'plain'], reasoning: ['marked'] } } };
  assert.equal(models.reasoningLabel('byo', 'marked', c), 'effort minimal|low|medium|high');
  assert.match(models.reasoningLabel('byo', 'plain', c, true), /^reasoning \(endpoint says; no effort sent until declared\)/);
  // No guessing from the name: an undeclared BYO model is not shown as reasoning, whatever it is called.
  assert.equal(models.reasoningLabel('byo', 'o3-mini', c), '');
  assert.equal(models.reasoningLabel('byo', 'plain', c), '');
  assert.equal(models.looksReasoning, undefined, 'name-based guessing is gone');
  const app = src('src/tui/App.tsx');
  assert.match(app, /Browse \$\{providerLabel\(p\)\} live list…/);
  assert.match(app, /reasoning: \[\.\.\.\(pc\.reasoning \?\? \[\]\), id\]/);
});

test('Extras: Enter submits dialog inputs even inside a pasted chunk', () => {
  const app = src('src/tui/App.tsx');
  // Moved into inputDialogChunk in 0.2.10 (behaviour tested in round9 "Enter inside a paste").
  assert.match(app, /const nl = ch\.search\(\/\[\\r\\n\]\/\);\n\s+return nl >= 0 \? \{ submit:/);
  assert.match(app, /if \('submit' in r\) return modal\.onSubmit\(r\.submit\);/);
  assert.match(app, /Enter submit · Esc cancel/);
  assert.match(src('src/harness.ts'), /const model = this\.cfg\.model;\n\s+const r = resolveLevel/);
});
