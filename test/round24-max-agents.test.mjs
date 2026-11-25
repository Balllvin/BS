// max_agents caps the session's live agents counting the main one: the backend child limit drops to
// max_agents - 1 on top of max_subagents, and max_agents 1 leaves no delegation tools at all.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync, utimesSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';

const h = await import('../dist/harness.js');
const c = await import('../dist/config.js');
const m = await import('../dist/modes.js');
const s = await import('../dist/skills.js');
const k = await import('../dist/kvcache.js');

const cfg = () => ({ ...c.DEFAULT_CONFIG });
const mode = m.MODES[0];
const find = (p, id) => p.find((e) => e && e.id === id);

test('childAgentCap: max_subagents alone, then tightened by max_agents', () => {
  assert.equal(h.childAgentCap(cfg()), 40);
  assert.equal(h.childAgentCap({ ...cfg(), maxSubagents: 0 }), 40, '0 keeps the default');
  assert.equal(h.childAgentCap({ ...cfg(), maxSubagents: 12 }), 12);
  assert.equal(h.childAgentCap({ ...cfg(), maxAgents: 10 }), 9, 'main + 9 children');
  assert.equal(h.childAgentCap({ ...cfg(), maxSubagents: 4, maxAgents: 10 }), 4, 'the lower cap wins');
  assert.equal(h.childAgentCap({ ...cfg(), maxSubagents: 40, maxAgents: 3 }), 2);
  assert.equal(h.childAgentCap({ ...cfg(), maxAgents: 1 }), 1, 'schema floor; delegation tools are off instead');
  assert.equal(h.soloAgent({ ...cfg(), maxAgents: 1 }), true);
  assert.equal(h.soloAgent({ ...cfg(), maxAgents: 2 }), false);
  assert.equal(h.soloAgent(cfg()), false);
});

test('the backend patch gets the tightened child limit', () => {
  assert.equal(find(h.buildPatch({ ...cfg(), maxAgents: 10 }, mode, process.cwd(), false), 'subagent').config.maxActiveSubagents, 9);
  assert.equal(find(h.buildPatch({ ...cfg(), maxSubagents: 4, maxAgents: 10 }, mode, process.cwd(), false), 'subagent').config.maxActiveSubagents, 4);
  assert.equal(find(h.buildPatch({ ...cfg(), maxAgents: 0 }, mode, process.cwd(), false), 'subagent').config.maxActiveSubagents, 40);
});

test('max_agents 1: no delegation tools, every delegation plugin disabled', () => {
  const p = h.buildPatch({ ...cfg(), maxAgents: 1 }, mode, process.cwd(), false);
  assert.ok(!p.some((e) => e && e.id === 'tool-subagent' && e.config), 'no subagent tool config');
  assert.equal(p.some((e) => e && e.insert && JSON.stringify(e.insert).includes('tool-subagent')), false, 'no subagent_* option tools');
  const off = p.filter((e) => e && e.disabled === true).map((e) => e.id);
  for (const id of ['tool-subagent', 'tool-subagent-fork', 'tool-subagent-control', 'agent-team', 'tool-agent-team', 'tool-workflow', 'workflow-ptc']) {
    assert.ok(off.includes(id), `${id} disabled`);
  }
  assert.equal(find(p, 'subagent').config.maxActiveSubagents, 1, 'runtime stays at the schema floor');
});

test('max_agents 2 still exposes the subagent tool and team', () => {
  const p = h.buildPatch({ ...cfg(), maxAgents: 2 }, mode, process.cwd(), false);
  assert.ok(find(p, 'tool-subagent'), 'the subagent tool is still there');
  assert.equal(find(p, 'subagent').config.maxActiveSubagents, 1);
  const off = p.filter((e) => e && e.disabled === true).map((e) => e.id);
  assert.ok(!off.includes('tool-subagent'), 'delegation is not disabled');
});

test('persona advertises exact concurrent subagent cap unless solo, for both OpenRouter and local providers', () => {
  const localCfg = (maxAgents) => ({
    ...cfg(),
    provider: 'local',
    model: 'local-model',
    maxAgents,
    providers: { local: { baseURL: 'http://127.0.0.1:8099/v1', models: ['local-model'], noKey: true } },
  });
  const personaOf = (c) => find(h.buildPatch(c, mode, process.cwd(), false), 'system-prompt').config.personaPrefix;

  for (const [maxAgents, expected] of [
    [2, 'up to 1 concurrent subagent at once'],
    [3, 'up to 2 concurrent subagents at once'],
    [11, 'up to 10 concurrent subagents at once'],
    [32, 'up to 31 concurrent subagents at once'],
  ]) {
    const orPersona = personaOf({ ...cfg(), maxAgents });
    const locPersona = personaOf(localCfg(maxAgents));
    assert.ok(orPersona.includes(expected), `OpenRouter maxAgents=${maxAgents} includes "${expected}"`);
    assert.ok(locPersona.includes(expected), `local noKey maxAgents=${maxAgents} includes "${expected}"`);
    assert.equal(locPersona, orPersona, `persona is identical across providers for maxAgents=${maxAgents}`);
  }

  for (const c of [{ ...cfg(), maxAgents: 1 }, localCfg(1)]) {
    const soloPersona = personaOf(c);
    assert.equal(soloPersona.includes('concurrent subagent'), false, `solo mode (${c.provider}) omits concurrent subagents sentence`);
  }
});

test('config set max_agents parses and maxAgents survives a save/load round', () => {
  const c2 = cfg();
  const def = c.applySetting(c2, 'max_agents', '8');
  assert.equal(def.key, 'max_agents');
  assert.equal(c2.maxAgents, 8);
  c.applySetting(c2, 'max_concurrent_agents', '4');
  assert.equal(c2.maxAgents, 4, 'the alias writes the same field');
  assert.throws(() => c.applySetting(c2, 'max_agents', '-1'));
});

test('a project file round-trips max_agents and rejects out-of-range values', () => {
  const d = mkdtempSync(join(tmpdir(), 'bs-r24-'));
  mkdirSync(join(d, '.git'));
  const file = join(d, '.bs', 'config.json');
  c.saveProjectConfig(file, { maxAgents: 5 });
  assert.equal(c.loadProjectConfig(d).values.maxAgents, 5);
  assert.equal(c.effectiveConfig(d).maxAgents, 5);
  writeFileSync(file, JSON.stringify({ maxAgents: 1000000 }));
  const bad = c.loadProjectConfig(d);
  assert.equal(bad.values.maxAgents, undefined, 'past the applySetting bound the field is ignored');
  assert.equal(bad.problems.length, 1, 'and the user is told');
  writeFileSync(file, JSON.stringify({ maxAgents: 999999 }));
  assert.equal(c.loadProjectConfig(d).values.maxAgents, 999999, 'the top of the applySetting bound is accepted');
  rmSync(d, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
});

test('kv_cache_ttl: files past the TTL go, fresh ones stay, 0 keeps everything', () => {
  const now = Date.now();
  const d = mkdtempSync(join(tmpdir(), 'bs-kv-'));
  const prevHome = process.env.BS_HOME;
  process.env.BS_HOME = d; // paths.kvCache = <BS_HOME>/kv-cache, read at call time
  mkdirSync(join(d, 'kv-cache'));
  const oldFile = join(d, 'kv-cache', 'old.bin');
  const freshFile = join(d, 'kv-cache', 'fresh.bin');
  writeFileSync(oldFile, 'x'); writeFileSync(freshFile, 'x');
  utimesSync(oldFile, new Date(now - 13 * 3600_000), new Date(now - 13 * 3600_000));
  assert.equal(k.sweepKvCache(12, now), 1);
  assert.equal(existsSync(oldFile), false);
  assert.equal(existsSync(freshFile), true);
  assert.equal(k.sweepKvCache(0, now), 0, '0 keeps everything');
  assert.equal(existsSync(freshFile), true);
  if (prevHome === undefined) delete process.env.BS_HOME; else process.env.BS_HOME = prevHome;
  rmSync(d, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 });
});

test('compact_threshold emits a compaction-basic policy; 0 leaves the backend default', () => {
  assert.equal(find(h.buildPatch({ ...cfg(), compactThreshold: 60 }, mode, process.cwd(), false), 'compaction-basic').config.thresholdRatio, 0.6);
  assert.equal(find(h.buildPatch({ ...cfg(), compactThreshold: 0 }, mode, process.cwd(), false), 'compaction-basic'), undefined, 'unset = backend default');
  assert.equal(find(h.buildPatch({ ...cfg(), compactThreshold: 200 }, mode, process.cwd(), false), 'compaction-basic').config.thresholdRatio, 0.95, 'clamped at 95%');
  assert.equal(find(h.buildPatch({ ...cfg(), compactThreshold: 5 }, mode, process.cwd(), false), 'compaction-basic').config.thresholdRatio, 0.17, 'floor at 17% (plugin requires > 16% retention)');
});

test('the bundled bs-local skill is discoverable', () => {
  const hit = s.listSkills().find((x) => x.name === 'bs-local');
  assert.ok(hit, 'bs-local in the bundled skills');
  assert.equal(hit.source, 'bundled');
  assert.match(hit.description, /cache/i);
});
