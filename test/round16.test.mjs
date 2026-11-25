// Round 16 (v0.2.17): a bscode start must not leave dsh-subprocess-* / dsh-spill-* folders in the temp dir
// (TUI /quit, TUI SIGHUP, terminal hangup, headless), and must never touch another run's folders.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, existsSync, rmSync, readdirSync, utimesSync, statSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r16-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
const harness = await import('../dist/harness.js');
const modes = await import('../dist/modes.js');
const cfgm = await import('../dist/config.js');
const tmparea = await import('../dist/tmparea.js');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;

// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
const mocks = [];
process.on('exit', () => { for (const k of mocks) try { k.kill('SIGTERM'); } catch { /* gone */ } });
async function mock() {
  const port = await freePort();
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_MODELS: 'mock-1' }, stdio: ['pipe', 'ignore', 'ignore'] });
  mocks.push(child);
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  return { url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
const byo = (url) => ({ harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'auto', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
  providers: { fakebyo: { baseURL: url, models: ['mock-1'], keyEnv: 'R16_MOCKKEY' } } });
process.env.R16_MOCKKEY = 'dummy-not-secret';
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const TOOL = '@tool bash {"command":"echo r16-tool-ran","description":"echo"}';

/** A fresh run: its own BS_HOME, project folder and OS temp dir (TMPDIR), so every dsh-* folder there is this run's. */
function sandbox(m) {
  const base = mkdtempSync(join(root, 'run-'));
  const home = join(base, 'home'), cwd = join(base, 'proj'), tmp = join(base, 'tmp');
  for (const d of [home, cwd, tmp]) mkdirSync(d, { recursive: true });
  assert.ok(home.startsWith(root) && existsSync(home), 'isolated BS_HOME');
  writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url)));
  writeFileSync(join(cwd, 'README.md'), 'r16\n');
  // Another run's folders, made before this one starts: they must survive.
  const other = [join(tmp, 'dsh-spill-OTHER1'), join(tmp, 'dsh-subprocess-OTHER2')];
  for (const d of other) mkdirSync(d, { mode: 0o700 });
  const env = { ...process.env, BS_HOME: home, TMPDIR: tmp, TMP: tmp, TEMP: tmp, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1' };
  const dsh = () => readdirSync(tmp).filter((n) => n.startsWith('dsh-'));
  return { base, home, cwd, tmp, env, other, dsh, ours: () => dsh().filter((n) => !n.includes('OTHER')) };
}
/** Pids of the backend processes started from this run's BS_HOME (to wait until they are gone). */
function backends(home) {
  const out = [];
  const want = `DSH_HOME=${join(home, 'harness')}`;
  if (!existsSync('/proc')) {
    // macOS: no /proc; `ps eww` prints each process's environment after its command line.
    for (const line of spawnSync('ps', ['eww', '-A', '-o', 'pid=,command='], { encoding: 'utf8', maxBuffer: 64 << 20 }).stdout.split('\n')) {
      if (line.includes(` ${want} `) || line.endsWith(` ${want}`)) out.push(Number(line.trim().split(/\s+/)[0]));
    }
    return out;
  }
  for (const p of readdirSync('/proc').filter((n) => /^\d+$/.test(n))) {
    try { const env = readFileSync(`/proc/${p}/environ`, 'utf8'); if (env.includes(`\0${want}\0`) || env.startsWith(`${want}\0`)) out.push(Number(p)); } catch { /* gone or not ours */ }
  }
  return out;
}
async function settle(s) {
  assert.ok(await until(() => backends(s.home).length === 0, 15000), `backend processes gone (${backends(s.home).join(',')})`);
}
function checkClean(s, label) {
  assert.deepEqual(s.ours(), [], `${label}: no dsh-* folder of this run left in TMPDIR (found ${s.ours().join(', ')})`);
  for (const d of s.other) assert.ok(existsSync(d), `${label}: another run's ${d} untouched`);
  const area = readdirSync(s.tmp).filter((n) => n.startsWith('bscode-'));
  assert.equal(area.length, 1, `${label}: one BS temp area`);
  const inArea = readdirSync(join(s.tmp, area[0])).sort();
  assert.ok(inArea.every((n) => n === 'spill' || n === 'run'), `${label}: the BS temp area holds only the spill root and run folders (${inArea.join(', ')})`);
  // v0.2.50: the backend's TMPDIR is <area>/run/<pid>; its dsh-* folders are gone once the run has ended.
  const runs = inArea.includes('run') ? readdirSync(join(s.tmp, area[0], 'run')) : [];
  const leftInRuns = runs.flatMap((p) => { try { return readdirSync(join(s.tmp, area[0], 'run', p)).filter((n) => n.startsWith('dsh-')); } catch { return []; } });
  assert.deepEqual(leftInRuns, [], `${label}: no dsh-* folder left in a run folder`);
}

/** A TUI on a pty. */
async function tui(s) {
  const env = { ...s.env, TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
  const c = ptySpawn(`stty cols 120 rows 40; ${process.execPath} ${CLI}`, { cwd: s.cwd, env, stdio: ['pipe', 'pipe', 'pipe'] });
  let out = '';
  let code = null;
  c.stdout.on('data', (b) => { out += b.toString(); });
  c.on('exit', (x) => { code = x; });
  const nodePid = () => cliPid(c.pid) ?? 0;
  const t = {
    child: c, out: () => out, code: () => code, nodePid,
    type: async (str) => { for (const ch of str) { c.stdin.write(ch); await sleep(10); } },
    stop: () => { const p = nodePid(); if (p) try { process.kill(p, 'SIGTERM'); } catch { /* gone */ } try { c.kill('SIGTERM'); } catch { /* done */ } },
  };
  assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
  await sleep(800);
  // One turn that runs a shell command, so the backend makes its subprocess and spill folders.
  await t.type(TOOL);
  c.stdin.write('\r');
  assert.ok(await until(() => /done after 1 tool call/.test(out), 40000), 'tool turn finished');
  await sleep(500);
  return t;
}

test('headless runs (plain reply and a shell tool turn) leave no dsh-* folder', { timeout: 120000 }, async () => {
  const m = await mock();
  try {
    const s = sandbox(m);
    for (const prompt of ['hello', TOOL]) {
      const r = spawnSync(process.execPath, [CLI, '-p', prompt], { cwd: s.cwd, env: s.env, encoding: 'utf8', timeout: 60000 });
      assert.equal(r.status, 0, r.stderr);
      if (prompt === TOOL) assert.match(r.stdout, /r16-tool-ran/);
      await settle(s);
      checkClean(s, `headless ${prompt === TOOL ? 'tool' : 'plain'}`);
    }
  } finally { m.stop(); }
});

test('TUI /quit after a tool turn leaves no dsh-* folder', { timeout: 120000 }, async () => {
  const m = await mock();
  const s = sandbox(m);
  const t = await tui(s);
  try {
    await t.type('/quit');
    t.child.stdin.write('\r');
    assert.ok(await until(() => t.code() !== null, 20000), 'TUI exited');
    await settle(s);
    checkClean(s, 'TUI /quit');
  } finally { t.stop(); m.stop(); }
});

test('TUI SIGHUP after a tool turn leaves no dsh-* folder', { timeout: 120000 }, async () => {
  const m = await mock();
  const s = sandbox(m);
  const t = await tui(s);
  try {
    const pid = t.nodePid();
    assert.ok(pid > 0, 'bscode pid');
    process.kill(pid, 'SIGHUP');
    assert.ok(await until(() => t.code() !== null, 20000), 'TUI exited');
    await settle(s);
    checkClean(s, 'TUI SIGHUP');
  } finally { t.stop(); m.stop(); }
});

test('terminal hangup (the pty goes away: SIGHUP to the whole foreground group) leaves no dsh-* folder', { timeout: 120000 }, async () => {
  const m = await mock();
  const s = sandbox(m);
  const t = await tui(s);
  try {
    t.child.kill('SIGKILL'); // the terminal emulator dies: the kernel hangs up the pty's foreground process group
    await settle(s);
    assert.ok(await until(() => t.nodePid() === 0 && backends(s.home).length === 0, 15000), 'bscode gone');
    checkClean(s, 'pty hangup');
  } finally { t.stop(); m.stop(); }
});

test('bscode killed outright (SIGKILL, as in a crash) still leaves no dsh-* folder: the backend sees stdin close', { timeout: 120000 }, async () => {
  const m = await mock();
  const s = sandbox(m);
  const t = await tui(s);
  try {
    const pid = t.nodePid();
    assert.ok(pid > 0, 'bscode pid');
    process.kill(pid, 'SIGKILL');
    await settle(s);
    checkClean(s, 'SIGKILL');
  } finally { t.stop(); m.stop(); }
});

test('the backend gets one fixed spill root in the BS temp area, with its own sweep off', () => {
  const cfg = { ...cfgm.loadConfig(), ...byo('http://127.0.0.1:9/v1') };
  const patch = harness.buildPatch(cfg, modes.getMode('ask'), root, true, false);
  const e = patch.find((x) => x.id === 'spill-local');
  assert.ok(e, 'spill-local entry');
  assert.equal(e.config.root, join(tmparea.tmpAreaPath(), 'spill'));
  assert.equal(e.config.cleanupPeriodDays, 0);
  assert.equal(statSync(tmparea.tmpAreaPath()).mode & 0o777, 0o700);
  assert.equal(statSync(e.config.root).mode & 0o777, 0o700);
});

test('the spill sweep removes only old spill files and old empty session folders', () => {
  const r = mkdtempSync(join(root, 'spill-'));
  const old = Date.now() / 1000 - 40 * 86400;
  const sOld = join(r, 'session-aaaaaaaaaaaa'), sNew = join(r, 'session-bbbbbbbbbbbb'), sEmpty = join(r, 'session-cccccccccccc');
  for (const d of [sOld, sNew, sEmpty, join(r, 'not-a-session')]) mkdirSync(d);
  writeFileSync(join(sOld, 'x-bash.txt'), 'old'); utimesSync(join(sOld, 'x-bash.txt'), old, old);
  writeFileSync(join(sOld, 'y-bash.txt'), 'new');
  writeFileSync(join(sNew, 'z-bash.txt'), 'new');
  writeFileSync(join(r, 'not-a-session', 'keep.txt'), 'old'); utimesSync(join(r, 'not-a-session', 'keep.txt'), old, old);
  utimesSync(sEmpty, old, old);
  const removed = tmparea.sweepSpillRoot(r);
  assert.deepEqual(removed.sort(), [join(sOld, 'x-bash.txt'), sEmpty].sort());
  assert.ok(existsSync(join(sOld, 'y-bash.txt')) && existsSync(join(sNew, 'z-bash.txt')) && existsSync(join(r, 'not-a-session', 'keep.txt')));
});
