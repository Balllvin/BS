// Round 22: a temporary 400 from the provider is retried before the run gives up; "~" in a file tool path is the home folder.
import { test, after } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync } from 'node:fs';
// The mock shows only the first 80 characters of a tool result, so the home folder is short to keep the file text in view.
const shortHome = mkdtempSync('/tmp/bs22h-');
after(() => rmSync(shortHome, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';

const root = mkdtempSync(join(tmpdir(), 'bs-r22-'));
after(() => rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }));
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

// A random port below the OS's ephemeral range (see round9): a closed listen(0) port can go to another file's mock.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });

async function startMock(env) {
  const port = await freePort();
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: join(root, `mock-${port}.log`), MOCK_MODELS: 'mock-1,mock-2', ...env }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { if ((await fetch(`http://127.0.0.1:${port}/v1/models`)).ok) break; } catch { /* not up yet */ } await sleep(100); }
  return { url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}

function run(url, prompt, extraEnv = {}) {
  const cwd = mkdtempSync(join(root, 'repo-'));
  const bsHome = mkdtempSync(join(root, 'bshome-'));
  writeFileSync(join(bsHome, 'config.json'), JSON.stringify({ harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'auto',
    providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2'], keyEnv: 'R22_MOCKKEY' } } }));
  const env = { ...process.env, BS_HOME: bsHome, R22_MOCKKEY: 'dummy-not-secret', NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', ...extraEnv };
  return spawnSync(process.execPath, [CLI, '-p', prompt], { cwd, env, encoding: 'utf8', timeout: 120000 });
}

test('a temporary 400 is retried: the run succeeds after the provider answers 400 twice', { timeout: 120000 }, async () => {
  const m = await startMock({ MOCK_400: 'mock-1', MOCK_400_TIMES: '2' });
  try {
    const r = run(m.url, 'say hi');
    assert.equal(r.status, 0, r.stdout + r.stderr);
    assert.match(r.stdout, /PONG from mock-1/);
  } finally { m.stop(); }
});

test('"~/file" in read is the home folder, not a folder named ~ inside the project', { timeout: 120000 }, async () => {
  const m = await startMock({});
  const home = shortHome;
  writeFileSync(join(home, 'notes.txt'), 'HOMEFILE-7\n');
  try {
    const r = run(m.url, '@tool read {"filePath":"~/notes.txt"}', { HOME: home });
    assert.equal(r.status, 0, r.stdout + r.stderr);
    // The mock shows only the first 80 characters of a result: the resolved path is enough to show where the file was read.
    assert.match(r.stdout, /<path>\/private\/tmp\/bs22h-[A-Za-z0-9]+\/notes\.txt<\/path>/, r.stdout + r.stderr);
  } finally { m.stop(); }
});
