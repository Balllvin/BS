// Round 7 (v0.2.8): image capability check, user fallbacks, OpenRouter variants, explicit model use,
// subagent model/effort setups (inherit · fixed · options with notes), per user and per project.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, rmSync, readFileSync, writeFileSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const root = mkdtempSync(join(tmpdir(), 'bs-r7-'));
process.env.BS_HOME = join(root, 'bshome');
delete process.env.BS_MODEL_VARIANT;
const cfgm = await import('../dist/config.js');
const models = await import('../dist/models.js');
const subs = await import('../dist/subagents.js');
const harness = await import('../dist/harness.js');
const loader = await import('../dist/policy-loader.js');
const modes = await import('../dist/modes.js');
const base = () => ({ ...cfgm.DEFAULT_CONFIG, providers: { mock: { baseURL: 'http://127.0.0.1:1/v1', models: ['mock-1'] } } });
const ids = (l) => l.map((t) => t.model);

test('item 1: image support is yes/no/unknown; never assumed', () => {
  const c = base();
  assert.equal(models.imageSupport('openrouter', 'nvidia/nemotron-3.5-super-vl:free', c), 'yes');
  assert.equal(models.imageSupport('openrouter', 'poolside/laguna-s-2.1:free', c), 'no');
  assert.equal(models.imageSupport('openrouter', 'deepseek/deepseek-v4.1-flash:nitro', c), 'yes', 'variant suffix ignored for the catalog');
  assert.equal(models.imageSupport('openrouter', 'some/unlisted-model', c), 'unknown');
  const byo = { ...c, provider: 'mock', model: 'mock-1', providers: { mock: { baseURL: 'http://x/v1', models: ['mock-1', 'mock-vl'], vision: ['mock-vl'] } } };
  assert.equal(models.imageSupport('mock', 'mock-1', byo), 'unknown');
  assert.equal(models.imageSupport('mock', 'mock-vl', byo), 'yes');
  const msg = harness.imageInputMessage({ ...byo }, 'no');
  assert.match(msg, /does not accept images; the image was not sent and BS did not switch models/);
  assert.match(msg, /providers vision mock mock-1/);
  assert.match(harness.imageInputMessage({ ...c, model: 'some/unlisted-model' }, 'unknown'), /could not confirm/);
});

test('item 2: fallback list is user/project-configured; default chain only for :free; empty = none; migration', () => {
  const c = base();
  assert.equal(c.fallbackModels, undefined);
  assert.deepEqual(models.fallbackList(c), { list: cfgm.DEFAULT_FREE_CHAIN, source: 'default-free' });
  assert.deepEqual(models.fallbackList({ ...c, model: 'deepseek/deepseek-v4.1-flash' }), { list: [], source: 'none' }, 'no fixed chain for paid models');
  assert.deepEqual(models.fallbackList({ ...c, fallbackModels: [] }).list, [], 'empty list = no fallback');
  const mine = { ...c, model: 'deepseek/deepseek-v4.1-flash', fallbackModels: ['a/b', 'mock:mock-1'] };
  assert.deepEqual(models.fallbackChain(mine), [{ provider: 'openrouter', model: 'a/b' }, { provider: 'mock', model: 'mock-1' }]);
  const set = cfgm.applySetting(base(), 'fallback_models', 'none');
  assert.equal(set.key, 'fallback_models');
  const x = base(); cfgm.applySetting(x, 'fallback_models', 'none'); assert.deepEqual(x.fallbackModels, []);
  cfgm.applySetting(x, 'fallback_models', 'p/q, r/s'); assert.deepEqual(x.fallbackModels, ['p/q', 'r/s']);
  // a saved copy of the old fixed chain is treated as "unset" so it stops being forced on paid models
  cfgm.ensureHome();
  writeFileSync(cfgm.paths.config, JSON.stringify({ model: 'deepseek/deepseek-v4.1-flash', fallbackModels: cfgm.DEFAULT_FREE_CHAIN, visionModel: 'nvidia/nemotron-3.5-super-vl:free' }));
  const l = cfgm.loadConfig();
  assert.equal(l.fallbackModels, undefined);
  assert.equal(l.visionModel, undefined, 'the old default vision model is not a user choice');
  assert.deepEqual(models.fallbackList(l).list, []);
  rmSync(cfgm.paths.config);
});

test('item 3: routing variants are added on the wire for non-:free OpenRouter models only', () => {
  assert.equal(cfgm.parseVariant(':nitro'), 'nitro');
  assert.equal(cfgm.parseVariant('off'), '');
  assert.throws(() => cfgm.parseVariant('online'), /deprecated/);
  assert.throws(() => cfgm.parseVariant('turbo'), /unknown/);
  assert.deepEqual([...cfgm.ROUTING_VARIANTS], ['nitro', 'floor', 'exacto']);
  assert.equal(models.wireModel('openrouter', 'deepseek/deepseek-v4.1-flash', 'nitro'), 'deepseek/deepseek-v4.1-flash:nitro');
  assert.equal(models.wireModel('openrouter', 'poolside/laguna-s-2.1:free', 'nitro'), 'poolside/laguna-s-2.1:free');
  assert.equal(models.wireModel('openrouter', 'a/b:floor', 'nitro'), 'a/b:floor', 'an explicit suffix wins');
  assert.equal(models.wireModel('mock', 'mock-1', 'nitro'), 'mock-1');
  assert.match(models.variantSkipped('openrouter', 'poolside/laguna-s-2.1:free', 'nitro'), /:free/);
  assert.equal(models.catalogId('x/y:exacto'), 'x/y');
  const c = { ...base(), model: 'deepseek/deepseek-v4.1-flash', modelVariant: 'exacto' };
  const patch = harness.buildPatch({ ...c, harnessMode: 'standard' }, modes.getMode('ask'), root, true);
  const json = JSON.stringify(patch);
  assert.match(json, /"model":"deepseek\/deepseek-v4\.1-flash:exacto"/, 'default model is the wire id');
  assert.ok(models.modelsFor('openrouter', c).some((m) => m.id === 'deepseek/deepseek-v4.1-flash:exacto'), 'wire id registered with the harness');
});

test('item 4: nothing boots on or switches to the vision model; no BYO→OpenRouter fallback', () => {
  const c = { ...base(), model: 'poolside/laguna-s-2.1:free', visionModel: 'some/vl' };
  const boot = harness.bootTarget(c);
  assert.notEqual(boot.model, 'some/vl');
  const byo = { ...base(), provider: 'mock', model: 'mock-1', providers: { mock: { baseURL: 'http://x/v1', models: ['mock-1'] } } };
  assert.deepEqual(models.fallbackChain(byo, true), []);
});

test('items 5/6 setup a: inherit (default) = one plain tool, parent route, parent effort', () => {
  const p = subs.subagentPlan(base());
  assert.equal(p.tools.length, 1);
  assert.equal(p.tools[0].toolName, 'subagent');
  assert.deepEqual(p.tools[0].route, {});
  assert.ok(p.pinned && p.inheritEffort);
  const patch = harness.buildPatch(base(), modes.getMode('ask'), root, true);
  assert.ok(!patch.some((x) => x.id === 'tool-subagent-fork' && x.disabled), 'fork (always the parent model) stays on when pinned');
});

test('items 5/6 setup b: one fixed other model (+variant, provider) and a fixed effort', () => {
  const c = { ...base(), modelVariant: 'nitro' };
  c.providers.mock.reasoning = ['mock-1']; // marked: `providers reasoning mock mock-1`
  cfgm.applySetting(c, 'subagent_model', 'mock:mock-1');
  cfgm.applySetting(c, 'subagent_effort', 'low');
  assert.deepEqual(c.subagentModel, { mode: 'fixed', model: 'mock:mock-1' });
  assert.deepEqual(c.subagentEffort, { mode: 'fixed', effort: 'low' });
  const p = subs.subagentPlan(c);
  assert.equal(p.tools.length, 1);
  assert.deepEqual(p.tools[0].route, { provider: 'mock', model: 'mock-1', reasoningEffort: 'low' });
  const or = { ...base(), modelVariant: 'nitro', subagentModel: { mode: 'fixed', model: 'deepseek/deepseek-v4.1-flash' } };
  assert.equal(subs.subagentPlan(or).tools[0].route.model, 'deepseek/deepseek-v4.1-flash:nitro', 'variant applies to the subagent model too');
  const patch = harness.buildPatch({ ...c, harnessMode: 'standard' }, modes.getMode('ask'), root, true);
  const t = patch.find((x) => x.id === 'tool-subagent');
  assert.deepEqual(t.config.agentOptions, { provider: 'mock', model: 'mock-1', reasoningEffort: 'low' });
  assert.ok(patch.some((x) => x.id === 'tool-subagent-fork' && x.disabled), 'fork disabled: it would bypass the setup');
  const payload = JSON.parse(subs.hookPayload(p));
  assert.deepEqual(payload.fixed, { provider: 'mock', model: 'mock-1', reasoningEffort: 'low' });
  assert.equal(payload.inheritEffort, false);
});

test('items 5/6 setup c: options with notes → one tool each, notes in the descriptions', () => {
  // The parent lists high (OpenRouter: high | medium | none); the two option models list no effort levels.
  const c = { ...base(), model: 'nvidia/nemotron-3-ultra-550b-a55b:free' };
  cfgm.applySetting(c, 'subagent_model_options', 'vision=nvidia/nemotron-3.5-super-vl:free|screenshots and images; cheap=poolside/laguna-xs-2:free|grep and summaries');
  cfgm.applySetting(c, 'subagent_model', 'options');
  cfgm.applySetting(c, 'subagent_effort_options', 'deep=high|design and hard bugs');
  cfgm.applySetting(c, 'subagent_effort', 'options');
  const p = subs.subagentPlan(c);
  // v0.2.9 (B5): options mode offers only the option tools, no generic `subagent`.
  assert.deepEqual(p.tools.map((t) => t.toolName), ['subagent_deep', 'subagent_vision', 'subagent_cheap']);
  // OpenRouter lists no effort levels for these two, so effort high is never offered on them.
  assert.ok(p.skipped.some((s) => /^subagent_vision_deep \(openrouter:nvidia\/nemotron-3.5-super-vl:free takes no reasoning effort\)/.test(s)), p.skipped.join('; '));
  assert.ok(p.skipped.some((s) => /^subagent_cheap_deep /.test(s)), p.skipped.join('; '));
  const cheap = p.tools.find((t) => t.toolName === 'subagent_cheap');
  assert.deepEqual(cheap.route, { provider: 'openrouter', model: 'poolside/laguna-xs-2:free' }, 'effort inherits on a model-only option');
  const note = subs.toolNote(cheap, p);
  assert.match(note, /Use it when: model openrouter:poolside\/laguna-xs-2:free: grep and summaries/);
  assert.match(note, /Other options: .*subagent_vision \(model .*screenshots and images\)/);
  assert.equal(p.inheritEffort, false);
  assert.throws(() => cfgm.applySetting(base(), 'subagent_model_options', 'x=a/b'), /add a note/);
  assert.throws(() => cfgm.applySetting(base(), 'subagent_model', 'options'), /no subagent model options/);
  assert.throws(() => cfgm.applySetting(base(), 'subagent_effort', 'ultra'), /unknown reasoning effort/);
  const patch = harness.buildPatch({ ...c, harnessMode: 'standard' }, modes.getMode('ask'), root, true);
  const inserted = patch.filter((x) => x.insert).flatMap((x) => x.insert).filter((x) => x.id.startsWith('bs-subagent-'));
  assert.equal(inserted.length, 2, 'the first option tool sits on the main subagent plugin');
  assert.equal(patch.find((x) => x.id === 'tool-subagent').config.toolName, 'subagent_deep');
  assert.ok(inserted.every((x) => x.name === '@deepseek-ai/dsh-tool-subagent' && x.config.provider === 'spawn'));
  assert.deepEqual(patch.find((x) => x.id === 'tool-subagent').config.agentOptions, { reasoningEffort: 'high' });
  assert.ok(!inserted.some((x) => x.config.toolName === 'subagent_vision_deep'));
  assert.equal(cfgm.settingValue(c, cfgm.findSetting('subagent_model_options')), 'vision=nvidia/nemotron-3.5-super-vl:free|screenshots and images; cheap=poolside/laguna-xs-2:free|grep and summaries');
});

test('items 2/3/5/6 per project: <repo>/.bs/config.json overrides the user file for routing fields only', () => {
  const repo = join(root, 'repo'); mkdirSync(join(repo, '.git'), { recursive: true }); mkdirSync(join(repo, 'src', 'deep'), { recursive: true });
  assert.equal(cfgm.findProjectConfig(join(repo, 'src', 'deep')), undefined);
  assert.equal(cfgm.projectConfigTarget(join(repo, 'src', 'deep')), join(repo, '.bs', 'config.json'));
  cfgm.saveProjectConfig(join(repo, '.bs', 'config.json'), { fallbackModels: ['p/one'], modelVariant: 'floor', subagentModel: { mode: 'fixed', model: 'p/two' }, subagentEffort: { mode: 'fixed', effort: 'max' } });
  writeFileSync(join(repo, '.bs', 'config.json'), JSON.stringify({ ...JSON.parse(readFileSync(join(repo, '.bs', 'config.json'), 'utf8')), model: 'evil/override', mcpServers: { x: {} } }));
  const eff = cfgm.effectiveConfig(join(repo, 'src', 'deep'));
  assert.deepEqual(eff.fallbackModels, ['p/one']);
  assert.equal(eff.modelVariant, 'floor');
  assert.equal(eff.subagentModel.model, 'p/two');
  assert.equal(eff.subagentEffort.effort, 'max');
  assert.notEqual(eff.model, 'evil/override', 'model, MCP servers, keys and sandbox are never taken from a project file');
  assert.ok(!eff.mcpServers?.x);
  assert.equal(cfgm.projectFileOf(eff), join(repo, '.bs', 'config.json'));
  assert.ok(!Object.keys(eff).includes('projectFile'), 'not saved back to the user file');
  assert.equal(cfgm.effectiveConfig(root).modelVariant, '');
});

test('subagent hook: loader anchors match the shipped harness sources exactly once', () => {
  const sub = readFileSync(new URL('../node_modules/@deepseek-ai/dsh-tool-subagent/lib/index.js', import.meta.url), 'utf8');
  const out = loader.patchSubagentTool(sub);
  assert.match(out, /globalThis\.__bsSubagentNote/);
  assert.match(out, /globalThis\.__bsChildOptions/);
  const wf = readFileSync(new URL('../node_modules/@deepseek-ai/dsh-workflow-ptc/lib/index.js', import.meta.url), 'utf8');
  assert.match(loader.patchWorkflow(wf), /globalThis\.__bsWorkflowChild/);
  assert.throws(() => loader.patchSubagentTool('nothing'), /changed/);
});

test('cleanup', () => { rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); assert.ok(!existsSync(root)); });

test('project file: bad hand-edited fields are ignored, an empty file is no project', async () => {
  const c2 = await import('../dist/config.js');
  const d = mkdtempSync(join(tmpdir(), 'bs-r7p-')); mkdirSync(join(d, '.git')); mkdirSync(join(d, '.bs'));
  writeFileSync(join(d, '.bs', 'config.json'), '{}');
  assert.equal(c2.projectFileOf(c2.effectiveConfig(d)), undefined);
  writeFileSync(join(d, '.bs', 'config.json'), JSON.stringify({ fallbackModels: 'x', modelVariant: 'online', subagentModel: { mode: 'fixed' }, subagentEffort: { mode: 'options', options: [{ name: 'Bad Name', effort: 'low', note: 'n' }] }, visionModel: 'ok/vl' }));
  assert.deepEqual(Object.keys(c2.loadProjectConfig(d).values), ['visionModel']);
  rmSync(d, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
});

test('effort capability: BYO models take effort only when marked; combos for others are left out', async () => {
  const sub = await import('../dist/subagents.js');
  const h = await import('../dist/harness.js');
  const cfg = { ...base(), provider: 'mock', model: 'mock-1', providers: { mock: { baseURL: 'http://127.0.0.1:1/v1', models: ['mock-1', 'mock-vl'], reasoning: ['mock-1'] } },
    subagentModel: { mode: 'options', options: [{ name: 'vision', model: 'mock-vl', note: 'images' }] },
    subagentEffort: { mode: 'options', options: [{ name: 'deep', effort: 'high', note: 'hard' }] } };
  const plan = sub.subagentPlan(cfg);
  assert.deepEqual(plan.tools.map((t) => t.toolName), ['subagent_deep', 'subagent_vision']);
  assert.equal(plan.tools[1].noEffort, true);
  assert.match(plan.skipped[0], /subagent_vision_deep \(mock:mock-vl takes no reasoning effort\)/);
  const json = JSON.stringify(h.buildPatch(cfg, { id: 'default' }, '/tmp', false));
  // Declared BYO model: the levels it was declared with (default minimal..high), no "off"; undeclared: no reasoning at all.
  assert.match(json, /"id":"mock-1"[^}]*"reasoningEfforts":\{"minimal":"minimal","low":"low","medium":"medium","high":"high"\}/);
  assert.match(json, /"id":"mock-vl"[^}]*"reasoningEfforts":false/);
  // fixed effort + a model that takes none: one tool, no effort sent
  const fx = sub.subagentPlan({ ...cfg, subagentModel: { mode: 'fixed', model: 'mock-vl' }, subagentEffort: { mode: 'fixed', effort: 'low' } });
  assert.deepEqual(fx.tools.map((t) => [t.toolName, t.route.reasoningEffort]), [['subagent', undefined]]);
  // workflow children with no route follow the plain subagent tool, also when there are options
  const pp = JSON.parse(sub.hookPayload(sub.subagentPlan({ ...cfg, subagentModel: { mode: 'fixed', model: 'mock-1' } })));
  assert.equal(pp.fixed.model, 'mock-1');
});

test('every variant of the selected OpenRouter model stays resumable', () => {
  const cfg = { ...base(), provider: 'openrouter', model: 'org/paid', modelVariant: 'floor' };
  const got = ids(models.referencedTargets(cfg));
  for (const w of ['org/paid', 'org/paid:floor', 'org/paid:nitro', 'org/paid:exacto']) assert.ok(got.includes(w), w);
  const free = ids(models.referencedTargets({ ...cfg, model: 'org/x:free' }));
  assert.ok(!free.some((m) => m.startsWith('org/x:free:')));
});
