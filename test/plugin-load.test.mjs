/**
 * Every harness plugin loads from the packed tarball through dsh's real plugin loader.
 * `npm pack` the repo, unpack it, then:
 *  1. `bscode -p` from the unpacked package (web on): the BS patch loads bs-bridge,
 *     shell-guard and bs-openrouter-web. harness.log must show no import failure.
 *  2. A plain `dsh headless` with the user patch BS wrote (~/.dsh/cordis.patch.yml):
 *     that loads session-watch. It must exit 0 with no fatal error. Before the fix it
 *     answered, then died 1.5 s later: "fatal load failure: cannot get property "settings"".
 * HOME is a temp folder, so ~/.bs and ~/.dsh here are temp folders too.
 */
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, readFileSync, readdirSync, rmSync, symlinkSync, existsSync, realpathSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join, resolve } from 'node:path';
import { spawn, spawnSync, execFileSync } from 'node:child_process';
import { createServer } from 'node:http';
import { pathToFileURL } from 'node:url';

const REPO = resolve(new URL('..', import.meta.url).pathname);
const MOCK = join(REPO, 'test', 'fixtures', 'mock-llm.mjs');
const root = mkdtempSync(join(tmpdir(), 'bs-pluginload-'));
after(() => rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));

const npm = process.platform === 'win32' ? 'npm.cmd' : 'npm';
// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });

/** Unpacked tarball with the repo's dependencies linked in. */
function unpack() {
  const out = execFileSync(npm, ['pack', '--ignore-scripts', '--json', '--pack-destination', root], { cwd: REPO, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] });
  const meta = JSON.parse(out)[0];
  const dir = join(root, 'unpacked');
  mkdirSync(dir);
  execFileSync('tar', ['-xzf', join(root, meta.filename), '-C', dir]);
  const pkg = join(dir, 'package');
  symlinkSync(join(REPO, 'node_modules'), join(pkg, 'node_modules'), 'dir');
  return { pkg, files: meta.files.map((f) => f.path) };
}

const PACK = unpack();
// Node loads the plugins through their real path (/private/var on macOS), so file: URLs must use it too.
const REAL_PKG = realpathSync(PACK.pkg);
const PLUGINS = readdirSync(join(REPO, 'harness-plugin')).filter((f) => f.endsWith('.mjs'));

async function withMock(fn) {
  const port = await freePort();
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_MODELS: 'mock-1' }, stdio: ['pipe', 'ignore', 'ignore'] });
  try {
    for (let i = 0; i < 50; i++) { try { if ((await fetch(`http://127.0.0.1:${port}/v1/models`)).ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
    return await fn(`http://127.0.0.1:${port}/v1`);
  } finally { child.kill('SIGTERM'); }
}

/** A clean env: temp HOME, BS_HOME = $HOME/.bs (so the desktop patch is written, into the temp home). */
function homeEnv(name) {
  const home = join(root, name);
  mkdirSync(join(home, '.bs'), { recursive: true });
  mkdirSync(join(home, 'proj'), { recursive: true });
  mkdirSync(join(home, 'tmp'), { recursive: true });
  const env = { ...process.env, HOME: home, BS_HOME: join(home, '.bs'), TMPDIR: join(home, 'tmp'), NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', R20_MOCKKEY: 'dummy-not-secret' };
  for (const k of ['BS_HARNESS_HOME', 'BS_SESSION_STORE', 'DSH_HOME', 'OPENROUTER_API_KEY', 'BS_OPENROUTER_API_KEY']) delete env[k];
  return { home, env };
}

const BAD = /failed to import|fatal load failure|did not activate|cannot get property|Error \[ERR_/;
test('the tarball ships every harness plugin', () => {
  for (const f of PLUGINS) assert.ok(PACK.files.includes(`harness-plugin/${f}`), `${f} missing from the packed files`);
  assert.ok(PLUGINS.includes('session-watch.mjs') && PLUGINS.includes('bs-bridge.mjs'));
});

for (const webTools of [true, false]) test(`bscode -p from the tarball loads its plugins with no load error (web ${webTools ? 'on' : 'off'})`, async () => {
  await withMock(async (url) => {
    const { home, env } = homeEnv(`home-p-${webTools}`);
    writeFileSync(join(home, '.bs', 'config.json'), JSON.stringify({ provider: 'fakebyo', model: 'mock-1', mode: 'auto', webTools,
      providers: { fakebyo: { baseURL: url, models: ['mock-1'], keyEnv: 'R20_MOCKKEY' } } }));
    const r = spawnSync(process.execPath, [join(PACK.pkg, 'dist', 'cli.js'), '-p', 'say hi'], { cwd: join(home, 'proj'), env, encoding: 'utf8', timeout: 120000 });
    assert.equal(r.status, 0, r.stdout + r.stderr);
    assert.match(r.stdout, /PONG from mock-1/);
    const bsPatch = readFileSync(join(home, '.bs', 'harness', 'bs.patch.yml'), 'utf8');
    assert.ok(bsPatch.includes(join(PACK.pkg, 'harness-plugin', 'bs-bridge.mjs')), 'bridge from the package');
    assert.equal(bsPatch.includes(pathToFileURL(join(REAL_PKG, 'harness-plugin', 'bs-openrouter-web.mjs')).href), webTools);
    const log = readFileSync(join(home, '.bs', 'logs', 'harness.log'), 'utf8');
    assert.doesNotMatch(log, BAD, log);
    assert.doesNotMatch(log, /warning|error/i, log);
    assert.doesNotMatch(r.stderr, BAD, r.stderr);
    // The run published the desktop entry, pointing at this package.
    const patch = readFileSync(join(home, '.dsh', 'cordis.patch.yml'), 'utf8');
    assert.ok(patch.includes(pathToFileURL(join(REAL_PKG, 'harness-plugin', 'session-watch.mjs')).href), patch);
  });
});

test('plain dsh headless with the desktop entry loads session-watch and exits 0', async () => {
  await withMock(async (url) => {
    const { home, env } = homeEnv('home-dsh');
    mkdirSync(join(home, '.dsh'), { recursive: true });
    const href = pathToFileURL(join(REAL_PKG, 'harness-plugin', 'session-watch.mjs')).href;
    writeFileSync(join(home, '.dsh', 'cordis.patch.yml'), `- insert:\n  - id: bs-session-watch\n    name: ${JSON.stringify(href)}\n    config:\n      notice: ${JSON.stringify(join(home, '.dsh', 'bs-sync-notice'))}\n`);
    const overlay = join(home, 'mock.patch.yml');
    writeFileSync(overlay, [
      '- id: llm-pi-ai', '  config:', '    providers:', '      fakebyo:', '        apiKeyEnv: R20_MOCKKEY', '        api: openai-completions',
      `        baseURL: ${url}`, '        models:', '          - id: mock-1', '            input: [text]',
      '- id: agent-default-model', '  config:', '    provider: fakebyo', '    model: mock-1', ''].join('\n'));
    const dsh = join(PACK.pkg, 'node_modules', '.bin', 'dsh');
    assert.ok(existsSync(dsh));
    const dump = spawnSync(dsh, ['headless', '--patch', overlay, '--dump-config'], { cwd: join(home, 'proj'), env, encoding: 'utf8', timeout: 60000 });
    assert.ok(dump.stdout.includes('bs-session-watch'), 'the user patch is part of every dsh profile');
    // Twice: the fast run disposes before the 1.5 s refresh, the slower one lets it fire.
    for (const prompt of ['say hi', '@slow say hi']) {
      const r = spawnSync(dsh, ['headless', '--patch', overlay, prompt], { cwd: join(home, 'proj'), env, encoding: 'utf8', timeout: 90000 });
      assert.equal(r.status, 0, r.stdout + r.stderr);
      assert.match(r.stdout, /PONG from mock-1/);
      assert.doesNotMatch(r.stdout + r.stderr, BAD, r.stderr);
    }
  });
});
