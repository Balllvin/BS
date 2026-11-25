/**
 * Stock PTC + agent teamwork defaults, opt-out switches, and the local-provider
 * boundary. The pure buildPatch tests pin the generated overlay; the headless test proves that
 * a noKey (local, OpenAI-compatible) provider works with the bridge ON.
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, readFileSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:http';

const REPO = resolve(new URL('..', import.meta.url).pathname);
const CLI = join(REPO, 'dist', 'cli.js');
const MOCK = join(REPO, 'test', 'fixtures', 'mock-llm.mjs');
const root = mkdtempSync(join(tmpdir(), 'bs-ptc-'));
after(() => rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));

const freePort = () => new Promise((res, rej) => {
  const one = (n) => {
    const p = 20000 + Math.floor(Math.random() * 28000);
    const s = createServer();
    s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port'))));
    s.listen(p, '127.0.0.1', () => s.close(() => res(p)));
  };
  one(20);
});

async function withMock(fn) {
  const port = await freePort();
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_MODELS: 'mock-1' }, stdio: ['pipe', 'ignore', 'ignore'] });
  try {
    for (let i = 0; i < 50; i++) {
      try { if ((await fetch(`http://127.0.0.1:${port}/v1/models`)).ok) break; } catch { /* not up */ }
      await new Promise((r) => setTimeout(r, 100));
    }
    return await fn(`http://127.0.0.1:${port}/v1`);
  } finally { child.kill('SIGTERM'); }
}

function homeEnv(name) {
  const home = join(root, name);
  mkdirSync(join(home, '.bs'), { recursive: true });
  mkdirSync(join(home, 'proj'), { recursive: true });
  mkdirSync(join(home, 'tmp'), { recursive: true });
  const env = { ...process.env, HOME: home, BS_HOME: join(home, '.bs'), TMPDIR: join(home, 'tmp'), NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1' };
  for (const k of ['BS_HARNESS_HOME', 'BS_SESSION_STORE', 'DSH_HOME', 'OPENROUTER_API_KEY', 'BS_OPENROUTER_API_KEY', 'BS_NO_BRIDGE']) delete env[k];
  return { home, env };
}

test('buildPatch: stock PTC + teamwork are on by default, fork enabled', async () => {
  const { buildPatch } = await import('../dist/harness.js');
  const { loadConfig } = await import('../dist/config.js');
  const { getMode } = await import('../dist/modes.js');
  const cfg = { ...loadConfig(), providers: { local: { baseURL: 'http://127.0.0.1:8099/v1', models: ['m'], noKey: true } } };
  const p = buildPatch(cfg, getMode('ask'), '/tmp', true);
  const ids = p.map((x) => x.id);
  assert.ok(ids.includes('tool-executor-native'), 'native executor row present');
  assert.equal(p.find((x) => x.id === 'tool-executor-native').disabled, true);
  assert.equal(p.find((x) => x.id === 'tool-executor-ptc').disabled, false);
  assert.deepEqual(p.find((x) => x.id === 'tool-fs').config, { applyPatch: false });
  assert.deepEqual(p.find((x) => x.id === 'agent-team'), { id: 'agent-team', config: { defaultEnabled: true } });
  assert.ok(!p.some((x) => x.id === 'tool-subagent-fork' && x.disabled === true), 'fork is not disabled in PTC');
  const providers = p.find((x) => x.id === 'llm-pi-ai').config.providers;
  assert.equal('apiKeyEnv' in providers.local, false, 'noKey provider has no credential ref');
  assert.ok('apiKeyEnv' in providers.openrouter, 'keyed providers keep their ref');
});

test('buildPatch: --harness-mode standard and --team off are a clean opt-out', async () => {
  const { buildPatch } = await import('../dist/harness.js');
  const { loadConfig } = await import('../dist/config.js');
  const { getMode } = await import('../dist/modes.js');
  const cfg = { ...loadConfig(), harnessMode: 'standard', team: false };
  const p = buildPatch(cfg, getMode('ask'), '/tmp', true);
  assert.ok(!p.some((x) => (x.id || '').startsWith('tool-executor-')), 'no executor overlay');
  assert.ok(!p.some((x) => x.id === 'agent-team'), 'no team overlay');
});

test('config set harness_mode / team validate and persist', () => {
  const { home, env } = homeEnv('config');
  const run = (args) => spawnSync(process.execPath, [CLI, ...args], { cwd: join(home, 'proj'), env, encoding: 'utf8' });
  assert.equal(run(['config', 'set', 'harness_mode', 'standard']).status, 0);
  assert.equal(run(['config', 'set', 'team', 'off']).status, 0);
  const cfg = JSON.parse(readFileSync(join(home, '.bs', 'config.json'), 'utf8'));
  assert.equal(cfg.harnessMode, 'standard');
  assert.equal(cfg.team, false);
  assert.notEqual(run(['config', 'set', 'harness_mode', 'bogus']).status, 0);
});

test('headless noKey local provider works with the bridge ON (BS_NO_BRIDGE not needed)', async () => {
  await withMock(async (url) => {
    const { home, env } = homeEnv('e2e');
    writeFileSync(join(home, '.bs', 'config.json'), JSON.stringify({
      provider: 'local', model: 'mock-1', mode: 'auto', harnessMode: 'ptc', team: true,
      providers: { local: { baseURL: url, models: ['mock-1'], noKey: true, api: 'openai-completions' } },
    }));
    const r = spawnSync(process.execPath, [CLI, '-p', 'say hi'], { cwd: join(home, 'proj'), env, encoding: 'utf8', timeout: 120000 });
    assert.equal(r.status, 0, r.stdout + r.stderr);
    assert.match(r.stdout, /PONG from mock-1/, r.stdout);
    assert.doesNotMatch(r.stderr, /MISSING_CREDENTIAL|no credential|no API key/i, r.stderr);
    const patch = readFileSync(join(home, '.bs', 'harness', 'bs.patch.yml'), 'utf8');
    assert.match(patch, /tool-executor-ptc/);
    assert.match(patch, /defaultEnabled: true/);
    assert.ok(!/local:[\s\S]{0,200}apiKeyEnv/.test(patch), 'local provider in patch has no apiKeyEnv');
    assert.match(patch, /bs-bridge\.mjs/, 'the bridge is actually enabled');
    const log = readFileSync(join(home, '.bs', 'logs', 'harness.log'), 'utf8');
    assert.doesNotMatch(log, /fatal load failure|failed to import|did not activate/i, log);
  });
});
