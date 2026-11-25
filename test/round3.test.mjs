import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, writeFileSync, rmSync, mkdirSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { deflateSync } from 'node:zlib';

process.env.BS_HOME = mkdtempSync(join(tmpdir(), 'bs-r3-'));
const ws = mkdtempSync(join(tmpdir(), 'bs-r3ws-'));
after(() => { rmSync(process.env.BS_HOME, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); rmSync(ws, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });

const cfg = await import('../dist/config.js');
const modes = await import('../dist/modes.js');
const harness = await import('../dist/harness.js');
const models = await import('../dist/models.js');
const images = await import('../dist/images.js');
const update = await import('../dist/update.js');
const providers = await import('../dist/providers.js');
const brand = await import('../dist/brand.js');
const bridge = await import('../harness-plugin/bs-bridge.mjs');

function png(w = 2, h = 2) {
  const crc = (buf) => { let c, crc = 0xffffffff; for (const b of buf) { c = (crc ^ b) & 0xff; for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1; crc = (crc >>> 8) ^ c; } return (crc ^ 0xffffffff) >>> 0; };
  const chunk = (type, data) => { const len = Buffer.alloc(4); len.writeUInt32BE(data.length); const td = Buffer.concat([Buffer.from(type), data]); const c = Buffer.alloc(4); c.writeUInt32BE(crc(td)); return Buffer.concat([len, td, c]); };
  const ihdr = Buffer.alloc(13); ihdr.writeUInt32BE(w, 0); ihdr.writeUInt32BE(h, 4); ihdr[8] = 8; ihdr[9] = 2;
  const raw = Buffer.alloc((w * 3 + 1) * h);
  return Buffer.concat([Buffer.from([0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a]), chunk('IHDR', ihdr), chunk('IDAT', deflateSync(raw)), chunk('IEND', Buffer.alloc(0))]);
}

test('command is bscode, never bs', () => {
  assert.equal(brand.COMMAND, 'bscode');
});

test('images: @path, quoted/dropped paths and file:// URLs attach; non-images stay in the text', () => {
  mkdirSync(join(ws, 'my pics'), { recursive: true });
  writeFileSync(join(ws, 'a.png'), png());
  writeFileSync(join(ws, 'my pics', 'b.png'), png());
  writeFileSync(join(ws, 'fake.png'), 'not an image');
  const r = images.extractImageRefs('what is in @a.png and @src/x.ts', ws);
  assert.deepEqual(r.paths, ['a.png']);
  assert.equal(r.text, 'what is in and @src/x.ts');
  const dropped = images.extractImageRefs(`'${join(ws, 'my pics', 'b.png')}'`, ws);
  assert.equal(dropped.paths.length, 1);
  assert.equal(dropped.text, '');
  const esc = images.extractImageRefs(`${join(ws, 'my\\ pics', 'b.png')}`, ws);
  assert.equal(esc.paths.length, 1);
  const a = images.loadImage(`file://${join(ws, 'a.png')}`, ws);
  assert.equal(a.mimeType, 'image/png');
  assert.ok(a.data.length > 10);
  assert.throws(() => images.loadImage('fake.png', ws), /not a PNG/);
  assert.throws(() => images.loadImage('missing.png', ws), /not found/);
});

test('vision: curated flags; candidates are image-capable and same-provider only (v0.2.8)', () => {
  const c = cfg.effectiveConfig();
  assert.equal(models.isVisionModel('openrouter', 'nvidia/nemotron-3.5-super-vl:free', c), true);
  assert.equal(models.isVisionModel('openrouter', 'deepseek/deepseek-v4.1-flash', c), true);
  assert.equal(models.isVisionModel('openrouter', 'poolside/laguna-s-2.1:free', c), false);
  const cands = models.visionCandidates(c);
  assert.ok(cands.length >= 1);
  assert.ok(cands.every((t) => models.isVisionModel(t.provider, t.model, c)));
  const local = { ...c, provider: 'local', model: 'm1', providers: { local: { baseURL: 'http://localhost:1/v1', models: ['m1', 'm2'] } } };
  assert.equal(models.visionCandidates(local).length, 0);
  // the session boots on the selected model when it takes images, else an own-provider vision model only to advertise image input
  const boot = harness.bootTarget(c, true);
  assert.ok(models.isVisionModel(boot.provider, boot.model, c));
  assert.equal(harness.bootTarget({ ...c, model: 'deepseek/deepseek-v4.1-flash' }, true).model, 'deepseek/deepseek-v4.1-flash');
});

test('privacy: telemetry off, phone-home plugins disabled, no secrets in the harness env', () => {
  const c = cfg.effectiveConfig();
  for (const id of ['session-telemetry-otel', 'command-feedback', 'deepseek-account', 'llm-deepseek', 'remote-access', 'web-search-deepseek', 'tool-plugin-manager']) assert.ok(harness.DISABLED_PLUGINS.includes(id), id);
  // Web tools are on by default for OpenRouter and OpenCode models (v0.2.46); with web_tools off they are disabled too.
  const patch = harness.buildPatch({ ...c, webTools: false }, modes.getMode('ask'), ws, true, true);
  const disabled = patch.filter((p) => p.disabled).map((p) => p.id);
  for (const id of [...harness.DISABLED_PLUGINS, ...harness.WEB_PLUGINS]) assert.ok(disabled.includes(id), `patch disables ${id}`);
  const onByDefault = harness.buildPatch({ ...c, provider: 'openrouter', webTools: undefined }, modes.getMode('ask'), ws, true, true).filter((p) => p.disabled).map((p) => p.id);
  for (const id of harness.DISABLED_PLUGINS) assert.ok(onByDefault.includes(id), `phone-home ${id} stays off with web tools on`);
  const saved = { ...process.env };
  process.env.OPENROUTER_API_KEY = 'sk-or-v1-TESTONLY0000000000000000';
  process.env.GITHUB_TOKEN = 'ghp_testonly';
  process.env.AWS_SECRET_ACCESS_KEY = 'x';
  process.env.ENV_SNAPSHOT = "export PAYMENT_API_TOKEN='abc'; export PATH=/bin";
  process.env.INNOCENT = 'ghp_ABCDEFGHIJKLMNOPQRSTUVWX';
  process.env.COPY_OF_KEY = 'prefix sk-or-v1-TESTONLY0000000000000000';
  process.env.PLAIN = 'hello';
  try {
    const env = harness.harnessEnv(c, modes.getMode('ask'), { openrouter: 'sk-or-v1-TESTONLY0000000000000000' }, true);
    assert.equal(env.DSH_TELEMETRY_MODE, 'off');
    for (const k of ['ENV_SNAPSHOT', 'INNOCENT', 'COPY_OF_KEY']) assert.equal(env[k], undefined, `${k} carries a secret value`);
    assert.equal(env.PLAIN, 'hello');
    assert.match(env.DSH_TELEMETRY_OTLP_URL, /^http:\/\/127\.0\.0\.1/);
    for (const [k, v] of Object.entries(env)) {
      assert.ok(!/KEY|TOKEN|SECRET/i.test(k), `env ${k} leaked`);
      assert.ok(!String(v).includes('TESTONLY'), `value of ${k} leaked`);
    }
    const legacy = harness.harnessEnv(c, modes.getMode('ask'), { openrouter: 'sk-or-v1-TESTONLY0000000000000000' }, false);
    assert.ok(Object.keys(legacy).some((k) => k.startsWith('BS_KEY_')), 'no-bridge fallback passes keys by env');
  } finally { process.env = saved; }
  assert.equal(cfg.redact('Authorization: Bearer abc.def sk-or-v1-abcdefghijkl', []), 'Authorization: Bearer [redacted] sk-or-[redacted]');
});

test('keys file is 0600 inside a 0700 home', () => {
  cfg.ensureHome();
  cfg.saveKey('openrouter', 'sk-or-v1-TESTONLY');
  assert.equal(statSync(cfg.paths.keys).mode & 0o777, 0o600);
  assert.equal(statSync(cfg.paths.home).mode & 0o777, 0o700);
  assert.equal(cfg.resolveKey('openrouter').source === 'env' || cfg.resolveKey('openrouter').source === 'file', true);
  cfg.saveKey('openrouter', undefined);
});

test('guards: destructive commands are detected; BS secrets are protected paths', () => {
  for (const c of ['rm -rf build', 'ls && rm a', 'git reset --hard HEAD~1', 'git push --force', 'find . -name x -delete', 'chmod -R 777 .', 'sudo dd if=/dev/zero of=/dev/sda', 'git clean -fdx', 'git branch -D x', 'xargs rm']) assert.ok(bridge.isDestructive(c), c);
  for (const c of ['ls -la', 'git status', 'npm test', 'echo rm', 'grep -r "rm -rf" .', 'git push origin main']) assert.ok(!bridge.isDestructive(c), c);
  const home = process.env.BS_HOME;
  assert.ok(bridge.isProtected(join(home, 'keys.json'), home));
  assert.ok(bridge.isProtected(join(home, 'logs', 'harness.log'), home));
  assert.ok(!bridge.isProtected(join(home, 'skills', 'x', 'SKILL.md'), home));
});

test('providers: presets, names, key env names', () => {
  assert.equal(providers.preset('groq').baseURL, 'https://api.groq.com/openai/v1');
  assert.equal(providers.preset('ollama').noKey, true);
  assert.ok(providers.validProviderName('my-llm'));
  assert.ok(!providers.validProviderName('openrouter'));
  assert.ok(!providers.validProviderName('Bad Name'));
  assert.equal(providers.bsKeyEnv('my-llm'), 'BS_MY_LLM_API_KEY');
  const c = { ...cfg.effectiveConfig(), providers: { groq: { baseURL: 'https://api.groq.com/openai/v1', models: ['m'], preset: 'groq' } } };
  assert.deepEqual(cfg.keyEnvFor('groq', c), ['BS_GROQ_API_KEY', 'GROQ_API_KEY']);
  assert.deepEqual(cfg.keyEnvFor('openrouter', c), ['BS_OPENROUTER_API_KEY', 'OPENROUTER_API_KEY']);
  assert.ok(providers.looksLikeOpenRouterKey('sk-or-v1-0123456789abcdef'));
});

test('update: semver order, channels, checksums, notice switches', () => {
  assert.equal(update.compareVersions('0.2.1', '0.2.0'), 1);
  assert.equal(update.compareVersions('0.2.0', '0.2.0-beta.1'), 1);
  assert.equal(update.compareVersions('0.2.0-beta.2', '0.2.0-beta.10'), -1);
  assert.equal(update.compareVersions('v0.10.0', '0.9.9'), 1);
  const rel = (v, pre = false) => ({ tag: `v${v}`, version: v, prerelease: pre, draft: false, notes: `notes ${v}`, published: '2026-10-23T00:00:00Z', assets: [] });
  const list = [rel('0.2.0'), rel('0.3.0-beta.1', true), rel('0.2.1')];
  assert.equal(update.pickLatest(list, 'stable').version, '0.2.1');
  assert.equal(update.pickLatest(list, 'beta').version, '0.3.0-beta.1');
  assert.match(update.changelogBetween(list, '0.2.0', '0.2.1'), /notes 0\.2\.1/);
  assert.doesNotMatch(update.changelogBetween(list, '0.2.0', '0.2.1'), /notes 0\.2\.0/);
  const sums = update.parseSums(`${'a'.repeat(64)}  bscode-0.2.1.tgz\n${'b'.repeat(64)} *install.sh\n`);
  assert.equal(sums.get('bscode-0.2.1.tgz'), 'a'.repeat(64));
  assert.equal(sums.get('install.sh'), 'b'.repeat(64));
  assert.equal(update.updateNoticeEnabled({ updateCheck: true }, {}), true);
  assert.equal(update.updateNoticeEnabled({ updateCheck: false }, {}), false);
  assert.equal(update.updateNoticeEnabled({ updateCheck: true }, { BSCODE_NO_UPDATE_CHECK: '1' }), false);
  assert.equal(update.updateNoticeEnabled({ updateCheck: true }, { CI: 'true' }), false);
  assert.equal(update.channelOf({ updateChannel: 'stable' }, { BSCODE_UPDATE_CHANNEL: 'beta' }), 'beta');
});

test('update notice: cached once a day, shown at most once a day', async () => {
  const now = Date.now();
  mkdirSync(join(process.env.BS_HOME, 'cache'), { recursive: true });
  writeFileSync(cfg.paths.updateCheck, JSON.stringify({ checked_at: now, channel: 'stable', latest_version: '99.0.0' }));
  const c = { ...cfg.effectiveConfig(), updateCheck: true };
  const saved = process.env.CI; delete process.env.CI;
  try {
    const first = await update.startupNotice(c, now);
    assert.match(first ?? '', /99\.0\.0 is available .*bscode update/);
    assert.equal(await update.startupNotice(c, now + 1000), undefined);
    assert.equal(await update.startupNotice({ ...c, updateCheck: false }, now + 2 * 86400000), undefined);
  } finally { if (saved !== undefined) process.env.CI = saved; }
});
