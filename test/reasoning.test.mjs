/**
 * Reasoning effort comes from OpenRouter's /models data (recorded fixture), never from guesses.
 * Isolated BS_HOME; this file never touches ~/.bs or ~/.dsh and makes no network request
 * (a local server stands in for openrouter.ai).
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, readFileSync, rmSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { createServer } from 'node:http';
import { spawnSync, spawn } from 'node:child_process';
import { fileURLToPath } from 'node:url';

const root = mkdtempSync(join(tmpdir(), 'bs-reasoning-'));
process.env.BS_HOME = join(root, 'bshome');
mkdirSync(process.env.BS_HOME, { recursive: true });
after(() => rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));

const fixture = JSON.parse(readFileSync(new URL('./fixtures/openrouter-models-reasoning.json', import.meta.url), 'utf8'));
const row = (id) => fixture.data.find((r) => r.id === id);
const r = await import('../dist/reasoning.js');
const models = await import('../dist/models.js');
const cfgm = await import('../dist/config.js');
const subs = await import('../dist/subagents.js');
const harness = await import('../dist/harness.js');
const CLI = fileURLToPath(new URL('../dist/cli.js', import.meta.url));
const spec = (id) => r.specFromOpenRouter(r.factsOf(row(id)));

test('OpenRouter facts → spec: only the levels OpenRouter lists', () => {
  const ultra = spec('nvidia/nemotron-3-ultra-550b-a55b:free');
  assert.equal(ultra.kind, 'levels');
  assert.deepEqual(ultra.levels, ['off', 'medium', 'high']);
  assert.deepEqual(ultra.wire, { off: 'none', medium: 'medium', high: 'high' });
  assert.equal(ultra.defaultLevel, 'high', 'default_effort high is sent by name, not "none"');
  const v4 = spec('deepseek/deepseek-v4-flash');
  assert.deepEqual(v4.levels, ['off', 'high', 'xhigh'], 'xhigh is its own level');
  assert.deepEqual(spec('deepseek/deepseek-v4.1-flash').levels, ['off', 'low', 'high', 'max']);
  // reasoning object but no supported_efforts: no effort selection at all.
  for (const id of ['poolside/laguna-s-2.1:free', 'poolside/laguna-xs-2.1:free', 'nvidia/nemotron-3.5-super-vl:free', 'google/gemma-4-31b-it:free']) {
    const s = spec(id); assert.equal(s.kind, 'fixed', id); assert.deepEqual(s.levels, [], id); assert.equal(s.wire, false, id);
  }
  assert.equal(spec('poolside/laguna-s-2.1:free').modelDefault, 'on');
  assert.equal(spec('google/gemma-4-31b-it:free').modelDefault, 'off');
  const flint = spec('recursive/flint-v1.0:free');
  assert.equal(flint.kind, 'always'); assert.equal(flint.wire, false);
  // No reasoning at all.
  const nemo = spec('mistralai/mistral-nemo');
  assert.equal(nemo.kind, 'none'); assert.equal(nemo.wire, false);
  // Routers list the params but have no reasoning object: no effort is claimed.
  assert.equal(spec('openrouter/free').kind, 'router');
  assert.equal(spec('openrouter/auto').wire, false);
  assert.equal(r.specFromOpenRouter(undefined).kind, 'unknown');
});

test('mandatory reasoning with levels never offers off; null supported_efforts = every gateway value', () => {
  const m = r.specFromOpenRouter({ param: true, reasoning: { mandatory: true, supported_efforts: ['high', 'none'], default_effort: 'high' } });
  assert.deepEqual(m.levels, ['high']); assert.equal(m.wire.off, undefined); assert.equal(m.defaultLevel, '');
  const all = r.specFromOpenRouter({ param: true, reasoning: { supported_efforts: null } });
  assert.deepEqual(all.levels, ['off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max']);
  const junk = r.specFromOpenRouter({ param: true, reasoning: { supported_efforts: ['ultra', 'high'] } });
  assert.deepEqual(junk.levels, ['high'], 'values outside the gateway list are dropped');
});

test('resolveLevel: listed levels pass, others are refused with what the model takes', () => {
  const ultra = spec('nvidia/nemotron-3-ultra-550b-a55b:free');
  assert.deepEqual(r.resolveLevel(ultra, ''), { level: 'high' });
  assert.deepEqual(r.resolveLevel(ultra, 'medium'), { level: 'medium' });
  assert.match(r.resolveLevel(ultra, 'low').error, /takes off \| medium \| high/);
  assert.match(r.resolveLevel(spec('recursive/flint-v1.0:free'), 'high').error, /takes no reasoning effort \(always reasons/);
  assert.match(r.resolveLevel(spec('mistralai/mistral-nemo'), 'low').error, /no reasoning on OpenRouter/);
  assert.deepEqual(r.resolveLevel(spec('poolside/laguna-s-2.1:free'), ''), { level: '' });
});

test('BS uses the cached live list first, then the recorded snapshot, then unknown', () => {
  const c = { ...cfgm.DEFAULT_CONFIG, model: 'nvidia/nemotron-3-ultra-550b-a55b:free' };
  const cache = join(process.env.BS_HOME, 'cache', 'openrouter-models.json');
  rmSync(cache, { force: true });
  assert.equal(models.reasoningFor('openrouter', c.model, c).source, 'openrouter-snapshot');
  assert.equal(models.reasoningFor('openrouter', 'example/never-heard:free', c).kind, 'unknown');
  assert.equal(models.reasoningLabel('openrouter', 'example/never-heard:free', c), 'reasoning ?');
  mkdirSync(join(process.env.BS_HOME, 'cache'), { recursive: true });
  const liveRows = [{ id: 'nvidia/nemotron-3-ultra-550b-a55b:free', context: 1, vision: false, tools: true, free: true, reasoning: { param: true, reasoning: { supported_efforts: ['low'], default_effort: 'low' } } },
    // The rest of the referenced targets (the default free fallback chain), so the cache is complete.
    ...models.referencedTargets(c).filter((t) => t.model !== c.model).map((t) => ({ id: t.model, context: 1, vision: false, tools: true, free: true, reasoning: { param: false } }))];
  writeFileSync(cache, JSON.stringify({ at: Date.now(), v: 2, models: liveRows }));
  const s = models.reasoningFor('openrouter', c.model, c);
  assert.equal(s.source, 'openrouter'); assert.deepEqual(s.levels, ['low'], 'the live list wins over the snapshot');
  assert.equal(models.reasoningDataStale(c), false);
  assert.equal(models.reasoningDataStale(c, Date.now() + models.REASONING_TTL_MS + 1), true, 'older than the TTL');
  assert.equal(models.reasoningDataStale({ ...c, model: 'example/not-cached:free' }), true, 'a model missing from the cache');
  // v1 caches (no reasoning facts) are not trusted for reasoning.
  writeFileSync(cache, JSON.stringify({ at: Date.now(), models: liveRows.map(({ reasoning, ...m }) => m) }));
  assert.equal(models.reasoningFor('openrouter', c.model, c).source, 'openrouter-snapshot');
  assert.equal(models.reasoningDataStale(c), true);
  rmSync(cache, { force: true });
});

test('fetch stores the reasoning facts (v2 cache) from /models', async () => {
  const srv = createServer((q, res) => { res.setHeader('content-type', 'application/json'); res.end(JSON.stringify({ data: fixture.data })); });
  await new Promise((ok) => srv.listen(0, '127.0.0.1', ok));
  try {
    // Async child: the stand-in server runs in this process.
    const out = await new Promise((ok) => { const ch = spawn(process.execPath, ['--input-type=module', '-e', `
      const m = await import(${JSON.stringify(new URL('../dist/models.js', import.meta.url).href)});
      const cfg = (await import(${JSON.stringify(new URL('../dist/config.js', import.meta.url).href)})).DEFAULT_CONFIG;
      await m.ensureReasoningData({ ...cfg, model: 'deepseek/deepseek-v4-flash' });
      const s = m.reasoningFor('openrouter', 'deepseek/deepseek-v4-flash', cfg);
      console.log(JSON.stringify({ source: s.source, levels: s.levels }));`], { env: { ...process.env, BS_HOME: join(root, 'fetchhome'), BS_OPENROUTER_BASE_URL: `http://127.0.0.1:${srv.address().port}/api/v1` } });
      let stdout = '', stderr = ''; ch.stdout.on('data', (d) => { stdout += d; }); ch.stderr.on('data', (d) => { stderr += d; });
      ch.on('close', (status) => ok({ status, stdout, stderr })); });
    assert.equal(out.status, 0, out.stderr);
    assert.deepEqual(JSON.parse(out.stdout.trim()), { source: 'openrouter', levels: ['off', 'high', 'xhigh'] });
    const cached = JSON.parse(readFileSync(join(root, 'fetchhome', 'cache', 'openrouter-models.json'), 'utf8'));
    assert.equal(cached.v, 2);
    assert.deepEqual(cached.models.find((x) => x.id === 'recursive/flint-v1.0:free').reasoning, { reasoning: { mandatory: true }, param: true });
  } finally { srv.close(); }
});

test('the harness gets exactly the listed levels (false = no reasoning param ever)', () => {
  rmSync(join(process.env.BS_HOME, 'cache', 'openrouter-models.json'), { force: true });
  const c = { ...cfgm.DEFAULT_CONFIG, providers: { byo: { baseURL: 'http://127.0.0.1:1/v1', models: ['think', 'plain', 'two'], reasoning: ['think', 'two'], reasoningLevels: { two: ['low', 'high'] } } } };
  const patch = harness.buildPatch(c, { id: 'default' }, root, false);
  const prov = patch.find((x) => x.id === 'llm-pi-ai').config.providers;
  const or = Object.fromEntries(prov.openrouter.models.map((m) => [m.id, m.reasoningEfforts]));
  assert.deepEqual(or['nvidia/nemotron-3-ultra-550b-a55b:free'], { off: 'none', medium: 'medium', high: 'high' });
  assert.deepEqual(or['deepseek/deepseek-v4-flash'], { off: 'none', high: 'high', xhigh: 'xhigh' });
  for (const id of ['poolside/laguna-s-2.1:free', 'recursive/flint-v1.0:free', 'google/gemma-4-31b-it:free']) assert.equal(or[id], false, id);
  const byo = Object.fromEntries(prov.byo.models.map((m) => [m.id, m.reasoningEfforts]));
  assert.deepEqual(byo, { think: { minimal: 'minimal', low: 'low', medium: 'medium', high: 'high' }, plain: false, two: { low: 'low', high: 'high' } });
});

test('effortLine / effortSent say what is sent, not what was asked', () => {
  const c = (model, effort = '') => ({ ...cfgm.DEFAULT_CONFIG, model, effort });
  assert.equal(models.effortLine(c('nvidia/nemotron-3-ultra-550b-a55b:free')), 'sends effort high (model default)');
  assert.equal(models.effortLine(c('nvidia/nemotron-3-ultra-550b-a55b:free', 'off')), 'sends effort off');
  assert.match(models.effortLine(c('nvidia/nemotron-3-ultra-550b-a55b:free', 'low')), /^sends its default effort high: reasoning_effort low not taken/);
  assert.equal(models.effortSent(c('poolside/laguna-s-2.1:free', 'high')), '');
  assert.match(models.effortLine(c('poolside/laguna-s-2.1:free', 'high')), /^sends no effort: reasoning_effort high not taken/);
  assert.equal(models.effortLine(c('poolside/laguna-s-2.1:free')), 'sends no effort (the model decides)');
});

test('subagents: effort options only on child models that list the level; inherited effort only when it fits', () => {
  const c = { ...cfgm.DEFAULT_CONFIG, model: 'deepseek/deepseek-v4-flash', providers: {} };
  cfgm.applySetting(c, 'subagent_model_options', 'ultra=nvidia/nemotron-3-ultra-550b-a55b:free|big; flint=recursive/flint-v1.0:free|fast');
  cfgm.applySetting(c, 'subagent_model', 'options');
  cfgm.applySetting(c, 'subagent_effort_options', 'x=xhigh|hardest; m=medium|middling');
  cfgm.applySetting(c, 'subagent_effort', 'options');
  const p = subs.subagentPlan(c);
  assert.deepEqual(p.tools.map((t) => t.toolName), ['subagent_x', 'subagent_ultra', 'subagent_ultra_m', 'subagent_flint']);
  assert.ok(p.skipped.some((s) => /^subagent_ultra_x \(openrouter:nvidia\/nemotron-3-ultra-550b-a55b:free takes off \| medium \| high\)/.test(s)), p.skipped.join('; '));
  assert.ok(p.skipped.some((s) => /^subagent_flint_x .*takes no reasoning effort/.test(s)));
  assert.ok(p.skipped.some((s) => /^subagent_m \(same model as you takes off \| high \| xhigh\)/.test(s)));
  // Inheritance in the child process: the parent's xhigh does not fit nemotron-ultra, so its default (high) is named instead.
  const payload = subs.hookPayload(subs.subagentPlan({ ...c, subagentEffort: { mode: 'inherit' } }));
  const hook = new URL('../dist/policy-hook.js', import.meta.url).href;
  const out = spawnSync(process.execPath, ['--input-type=module', '-e', `
    await import(${JSON.stringify(hook)});
    const f = globalThis.__bsChildOptions;
    console.log(JSON.stringify([
      f('subagent_ultra', { reasoningEffort: 'xhigh' }, { provider: 'openrouter', model: 'nvidia/nemotron-3-ultra-550b-a55b:free' }),
      f('subagent_ultra', { reasoningEffort: 'medium' }, { provider: 'openrouter', model: 'nvidia/nemotron-3-ultra-550b-a55b:free' }),
      f('subagent_flint', { reasoningEffort: 'xhigh' }, { provider: 'openrouter', model: 'recursive/flint-v1.0:free' }),
      globalThis.__bsWorkflowChild ? globalThis.__bsWorkflowChild({ provider: 'openrouter', model: 'nvidia/nemotron-3-ultra-550b-a55b:free' }) : null,
    ]));`], { encoding: 'utf8', env: { ...process.env, BS_SUBAGENTS: payload } });
  assert.equal(out.status, 0, out.stderr);
  const [a, b, f, w] = JSON.parse(out.stdout.trim().split('\n').pop());
  assert.equal(a.reasoningEffort, 'high');
  assert.equal(b.reasoningEffort, 'medium');
  assert.equal(f.reasoningEffort, undefined, 'flint takes no effort: nothing sent');
  if (w) assert.equal(w.agentOptions.reasoningEffort, 'high');
});

/** CLI with its own BS home and a fresh v2 cache from the fixture (so no fetch). */
function cli(args, cfg, env = {}) {
  const home = mkdtempSync(join(root, 'home-'));
  mkdirSync(join(home, 'cache'), { recursive: true });
  writeFileSync(join(home, 'cache', 'openrouter-models.json'), JSON.stringify({ at: Date.now(), v: 2, models: fixture.data.map((m) => ({ id: m.id, context: m.context_length ?? 0, vision: false, tools: true, free: m.id.endsWith(':free'), reasoning: r.factsOf(m) })) }));
  writeFileSync(join(home, 'config.json'), JSON.stringify(cfg));
  assert.ok(existsSync(home) && home.startsWith(root));
  const x = spawnSync(process.execPath, [CLI, ...args], { cwd: root, encoding: 'utf8', timeout: 60000, env: { ...process.env, BS_HOME: home, NO_COLOR: '1', BS_OPENROUTER_BASE_URL: 'http://127.0.0.1:9/api/v1', OPENROUTER_API_KEY: 'dummy-not-a-key', ...env } });
  return { code: x.status, out: x.stdout, err: x.stderr, home };
}

test('CLI: -p refuses an effort the model does not list, before any request', () => {
  const base = { ...cfgm.DEFAULT_CONFIG, providers: {} };
  const a = cli(['-p', 'hi', '--model', 'recursive/flint-v1.0:free', '--reasoning-effort', 'high'], base);
  assert.notEqual(a.code, 0);
  assert.match(a.err, /reasoning effort high not available: recursive\/flint-v1\.0:free takes no reasoning effort \(always reasons/);
  const b = cli(['-p', 'hi', '--model', 'nvidia/nemotron-3-ultra-550b-a55b:free', '--reasoning-effort', 'low'], base);
  assert.match(b.err, /reasoning effort low not available: .* takes off \| medium \| high/);
  const d = cli(['-p', 'hi', '--model', 'mistralai/mistral-nemo', '--effort', 'medium'], base);
  assert.match(d.err, /not available: mistralai\/mistral-nemo takes no reasoning effort \(no reasoning on OpenRouter/);
});

test('CLI: config set refuses unlisted levels; models / doctor show what is sent', () => {
  const base = { ...cfgm.DEFAULT_CONFIG, model: 'deepseek/deepseek-v4-flash', providers: {} };
  const bad = cli(['config', 'set', 'reasoning_effort', 'medium'], base);
  assert.notEqual(bad.code, 0); assert.match(bad.err + bad.out, /reasoning effort medium not available: deepseek\/deepseek-v4-flash takes off \| high \| xhigh/);
  const ok = cli(['config', 'set', 'reasoning_effort', 'xhigh'], base);
  assert.equal(ok.code, 0, ok.err);
  assert.equal(JSON.parse(readFileSync(join(ok.home, 'config.json'), 'utf8')).effort, 'xhigh', 'xhigh is kept, not turned into max');
  const m = cli(['models'], base);
  assert.equal(m.code, 0, m.err);
  assert.match(m.out, /reasoning: deepseek\/deepseek-v4-flash effort off \| high \| xhigh \(model default high\); sends effort high \(model default\)/);
  const doc = cli(['doctor', '--json'], { ...base, model: 'poolside/laguna-s-2.1:free', effort: 'high' });
  const j = JSON.parse(doc.out.slice(doc.out.indexOf('{')));
  assert.match(j.reasoning, /reasoning on by default; OpenRouter offers no effort levels/);
  assert.equal(j.reasoning_effort_sent, 'none');
  assert.match(j.reasoning_effort_note, /^sends no effort: reasoning_effort high not taken/);
});

test('providers reasoning --levels declares BYO levels; off is not a level you declare', () => {
  const base = { ...cfgm.DEFAULT_CONFIG, providers: { byo: { baseURL: 'http://127.0.0.1:1/v1', models: ['a', 'b'] } } };
  const x = cli(['providers', 'reasoning', 'byo', 'a', '--levels', 'low,high'], base);
  assert.equal(x.code, 0, x.err);
  const pc = JSON.parse(readFileSync(join(x.home, 'config.json'), 'utf8')).providers.byo;
  assert.deepEqual(pc.reasoning, ['a']); assert.deepEqual(pc.reasoningLevels, { a: ['low', 'high'] });
  const y = cli(['providers', 'reasoning', 'byo', 'a', '--levels', 'off,high'], base);
  assert.notEqual(y.code, 0);
});
