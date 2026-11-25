// Round 13: bracketed paste never answers a dialog (B41); allow-always takes a
// confirm step (B42); the settings file holds only what the user set (B43).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn, spawnSync } from 'node:child_process';
import { createServer } from 'node:net';
import { ptySpawn, cliPid } from './pty.mjs';

const root = mkdtempSync(join(tmpdir(), 'bs-r13-'));
// Delete this file's temp tree when the process exits (only ever a bs-r* folder under the OS temp dir).
// process 'exit', not node:test after(): after() can run before tests registered past a top-level await.
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
const cfgm = await import('../dist/config.js');
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;

// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = createServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
async function mock(extra = {}) {
  const port = await freePort();
  const log = join(root, `mock-${port}.log`);
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_LOG: log, MOCK_MODELS: 'mock-1,mock-2,mock-think', ...extra }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  return { port, log, url: `http://127.0.0.1:${port}/v1`, stop: () => child.kill('SIGTERM') };
}
const byo = (url, more = {}) => ({ ...cfgm.DEFAULT_CONFIG, harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'ask', subagentModel: { mode: 'fixed', model: 'fakebyo:mock-1' },
  providers: { fakebyo: { baseURL: url, models: ['mock-1', 'mock-2', 'mock-think'], keyEnv: 'R13_MOCKKEY', reasoning: ['mock-think'] } }, ...more });
process.env.R13_MOCKKEY = 'dummy-not-secret';
const repo = () => { const d = mkdtempSync(join(root, 'repo-')); writeFileSync(join(d, 'README.md'), 'r13\n'); return d; };
const until = async (f, ms = 20000) => { const t = Date.now(); while (Date.now() - t < ms) { if (f()) return true; await new Promise((r) => setTimeout(r, 100)); } return false; };
const sleep = (ms) => new Promise((r) => setTimeout(r, ms));
const UP = '\x1b[A', DOWN = '\x1b[B';

/** A TUI under a pty with the mock as a BYO provider. Returns { home, cwd, write, type, out(), since(mark), stop }. */
async function tui(m, cfg = {}) {
  const cwd = repo();
  const home = mkdtempSync(join(root, 'home-'));
  writeFileSync(join(home, 'config.json'), JSON.stringify(byo(m.url, cfg)));
  const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', TERM: 'xterm-256color', COLUMNS: '120', LINES: '40' };
  const c = ptySpawn(`${process.execPath} ${CLI}`, { cwd, env, stdio: ['pipe', 'pipe', 'pipe'] });
  let out = '';
  c.stdout.on('data', (b) => { out += b.toString(); });
  const t = {
    home, cwd, child: c, out: () => out, mark: () => out.length, since: (n) => out.slice(n),
    write: (s) => c.stdin.write(s),
    /** Type like a person: one key per write. */
    type: async (s) => { for (const ch of s) { c.stdin.write(ch); await sleep(15); } },
    stop: () => {
      const pid = spawnSync('pgrep', ['-P', String(c.pid), '-f', 'dist/cli.js'], { encoding: 'utf8' }).stdout.trim().split('\n')[0];
      if (pid) try { process.kill(Number(pid), 'SIGTERM'); } catch { /* gone */ }
      try { c.kill('SIGTERM'); } catch { /* done */ }
    },
  };
  assert.ok(await until(() => /:dashboard/.test(out), 30000), 'TUI ready');
  await sleep(800);
  return t;
}
const count = (s, re) => (s.match(re) || []).length;
const pongs = (t) => count(t.out(), /PONG from/g);
const send = async (t, line) => { t.write(line); await sleep(300); t.write('\r'); };



const cli = (home, ...args) => spawnSync(process.execPath, [CLI, ...args], { env: { ...process.env, BS_HOME: home, BSCODE_NO_UPDATE_CHECK: '1' }, encoding: 'utf8' });
const fileOf = (home) => JSON.parse(readFileSync(join(home, 'config.json'), 'utf8'));

test('B43: config set writes only the key it sets; unset removes it; defaults never land in the file', () => {
  const home = mkdtempSync(join(root, 'cfg-'));
  assert.equal(cli(home, 'config', 'set', 'max_steps', '50').status, 0);
  assert.deepEqual(fileOf(home), { maxSteps: 50 }, 'no defaults written next to the one key');
  cli(home, 'config', 'set', 'approval_key_window_ms', '400');
  assert.equal(fileOf(home).approvalKeyWindowMs, 400);
  cli(home, 'config', 'unset', 'approval_key_window_ms');
  assert.deepEqual(fileOf(home), { maxSteps: 50 }, 'unset removes the key');
  assert.equal(cli(home, 'config', 'get', 'approval_key_window_ms').stdout.trim(), '250', 'the default applies again');
  cli(home, 'config', 'set', 'show_tips', 'true');
  assert.deepEqual(fileOf(home), { maxSteps: 50, showTips: true }, 'an explicit set of a default value is kept');
  cli(home, 'config', 'unset', 'show_tips'); cli(home, 'config', 'unset', 'max_steps');
  assert.deepEqual(fileOf(home), {});
  // Every simple setting: set then unset leaves the file empty again.
  for (const d of cfgm.SETTINGS.filter((x) => ['int', 'bool'].includes(x.kind))) {
    const v = d.kind === 'int' ? '7' : String(!cfgm.DEFAULT_CONFIG[d.field]);
    const r = cli(home, 'config', 'set', d.key, v);
    if (r.status !== 0) continue;
    cli(home, 'config', 'unset', d.key);
    assert.deepEqual(fileOf(home), {}, `${d.key}: set + unset leaves nothing behind`);
  }
  // A file from 0.2.13 (approvalKeyWindowMs: 250 everywhere) loses that stale default on the next save; other keys stay.
  writeFileSync(join(home, 'config.json'), JSON.stringify({ model: 'x/y:free', provider: 'openrouter', maxSteps: 200, approvalKeyWindowMs: 250 }));
  cli(home, 'config', 'set', 'max_repeat_tool_calls', '7');
  assert.deepEqual(fileOf(home), { model: 'x/y:free', provider: 'openrouter', maxSteps: 200, maxRepeatToolCalls: 7 });
});

const PS = '\x1b[200~', PE = '\x1b[201~';
const paste = (t, text) => t.write(PS + text + PE);
const open = (t, n, sub = false) => async () => {
  const k = t.mark();
  if (sub) {
    const s = `@tool bash {\\"command\\":\\"echo F > f${n}.txt\\",\\"description\\":\\"f${n}\\"}\\n\\n`;
    await send(t, `@tool subagent {"prompt":"${s}","description":"writer${n}"}`);
    assert.ok(await until(() => /from subagent/.test(t.since(k)) && new RegExp(`echo F > f${n}\\.txt`).test(t.since(k)), 40000), `subagent dialog for f${n}`);
  } else {
    await send(t, `@tool bash {"command":"echo F > f${n}.txt","description":"f${n}"}`);
    assert.ok(await until(() => new RegExp(`echo F > f${n}\\.txt`).test(t.since(k)) && /Esc reject/.test(t.since(k)), 30000), `dialog for f${n}`);
  }
  await sleep(1000);
};
/** Reject the open dialog and wait for the turn (and any queued message) to finish. */
const rejectAndSettle = async (t) => { const p = pongs(t); t.write('\x1b'); await until(() => pongs(t) > p, 30000); await sleep(1000); };

async function pasteCases(t, sub, label) {
  const f = (n) => join(t.cwd, `f${n}.txt`);
  // B41-1: a one-character bracketed paste of y never answers.
  await open(t, 1, sub)();
  let k = t.mark();
  paste(t, 'y'); await sleep(1500);
  assert.equal(existsSync(f(1)), false, `${label}: pasted "y" did not approve`);
  assert.match(t.since(k), /pasted text goes to the input box/, `${label}: pasted "y" is text`);
  assert.doesNotMatch(t.since(k), /\[20[01]~/, `${label}: no paste markers shown`);
  assert.match(t.since(k), /Permission requested/, `${label}: dialog still open`);
  t.write('\x15'); await sleep(300); t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
  // B41-2: a pasted "a" + Enter never answers and never grants allow-always (no confirm either).
  k = t.mark();
  paste(t, 'a\r'); await sleep(1500);
  assert.equal(existsSync(f(1)), false, `${label}: pasted "a\\r" did not approve`);
  assert.doesNotMatch(t.since(k), /Allow always for this session\?/, `${label}: pasted a does not open the confirm`);
  assert.doesNotMatch(t.since(k), /\[20[01]~/);
  // B41-3: Enter after the paste queues the pasted text; the dialog is still waiting.
  t.write('\r'); await sleep(1500);
  assert.equal(existsSync(f(1)), false, `${label}: Enter after a paste did not approve`);
  assert.match(t.since(k), /queued "a"/, `${label}: Enter queued the pasted text`);
  await rejectAndSettle(t);
  // B41-4: markers sent on their own (by hand, split over writes) are stripped, and what is between them is a paste.
  await open(t, 2, sub)();
  k = t.mark();
  t.write(PS); await sleep(200); t.write('n'); await sleep(200); t.write(PE); await sleep(1500);
  assert.equal(existsSync(f(2)), false);
  assert.doesNotMatch(t.since(k), /\[20[01]~/, `${label}: split markers stripped`);
  assert.doesNotMatch(t.since(k), /done after/, `${label}: split-marker "n" did not reject either`);
  assert.match(t.since(k), /Permission requested/, `${label}: dialog still open after split-marker paste`);
  t.write('\x15'); await sleep(300); t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
  // B42-1: "a", a 400 ms pause, then "dd a test" is the message "add a test", never allow-always.
  k = t.mark();
  t.write('a'); await sleep(400); await t.type('dd a test'); await sleep(1500);
  assert.equal(existsSync(f(2)), false, `${label}: a + 400 ms + "dd a test" did not approve`);
  assert.match(t.since(k), /add a test/, `${label}: the input box holds "add a test"`);
  t.write('\r'); await sleep(1500);
  assert.match(t.since(k), /queued "add a test"/, `${label}: queued as a message`);
  assert.equal(existsSync(f(2)), false);
  await rejectAndSettle(t);
  // B42-2: a lone a opens the confirm; Enter there (No preselected) goes back; n goes back; a paste of y does not confirm.
  await open(t, 3, sub)();
  k = t.mark();
  t.write('a');
  assert.ok(await until(() => /Allow always for this session\? y\/N/.test(t.since(k)), 20000), `${label}: lone a asks to confirm`);
  await sleep(1000);
  t.write('\r'); await sleep(1200);
  assert.equal(existsSync(f(3)), false, `${label}: Enter on the confirm (No preselected) did not approve`);
  assert.match(t.since(k), /not allowed always/, `${label}: Enter on No goes back`);
  k = t.mark();
  t.write('a'); assert.ok(await until(() => /Allow always for this session\? y\/N/.test(t.since(k)), 20000)); await sleep(1000);
  paste(t, 'y'); await sleep(1500);
  assert.equal(existsSync(f(3)), false, `${label}: a paste never confirms`);
  t.write('\x15'); await sleep(300); t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
  // B42-3: "a" then "y" typed right away (inside the confirm's arm time) is text, not the confirm.
  k = t.mark();
  t.write('a'); await until(() => /Allow always for this session\? y\/N/.test(t.since(k)), 20000); await sleep(100);
  t.write('y'); await sleep(1500);
  assert.equal(existsSync(f(3)), false, `${label}: y right after the confirm opened is text`);
  assert.match(t.since(k), /ay/, `${label}: "ay" went to the input box`);
  t.write('\x15'); await sleep(300); t.write(DOWN); await sleep(200); t.write(UP); await sleep(300);
  // B42-4: a lone a, then (after the confirm arms) a lone y: allowed always.
  k = t.mark();
  t.write('a'); assert.ok(await until(() => /Allow always for this session\? y\/N/.test(t.since(k)), 20000)); await sleep(1000);
  t.write('y');
  assert.ok(await until(() => existsSync(f(3)), 20000), `${label}: a then y allows always`);
  await sleep(1500);
}

test('B41 + B42: main agent — pastes never answer; allow-always needs a confirmed second step', { timeout: 240000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try { await pasteCases(t, false, 'main'); } catch (e) { if (process.env.R13_DUMP) writeFileSync(`${process.env.R13_DUMP}-main.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
});

test('B41 + B42: subagent dialog — the same cases', { timeout: 300000 }, async () => {
  const m = await mock();
  const t = await tui(m);
  try { await pasteCases(t, true, 'subagent'); } catch (e) { if (process.env.R13_DUMP) writeFileSync(`${process.env.R13_DUMP}-sub.txt`, t.out()); throw e; } finally { t.stop(); m.stop(); }
});

test('B41: bracketed paste is turned on at start and off on exit (quit, SIGTERM, SIGINT); a prompt paste never submits', { timeout: 120000 }, async () => {
  const m = await mock();
  try { for (const how of ['quit', 'SIGTERM', 'SIGINT']) {
    const t = await tui(m);
    let k = t.mark();
    assert.match(t.out(), /\x1b\[\?2004h/, `${how}: bracketed paste on at start`);
    if (how === 'quit') {
      paste(t, 'hello paste\rsecond line\r'); await sleep(1500);
      assert.doesNotMatch(t.since(k), /PONG from/, 'a paste in the prompt does not submit');
      assert.doesNotMatch(t.since(k), /\[20[01]~/, 'no markers in the prompt');
      assert.match(t.since(k), /hello paste/);
      // Ctrl+U deletes to the start of the line (then the newline before it): clear the two pasted lines.
      for (let i = 0; i < 6; i++) { t.write('\x15'); await sleep(150); }
      t.write('\x04'); // Ctrl+D on an empty prompt quits
    } else {
      // script runs `sh -c node …`: signal the node process itself (its cmdline starts with the node binary).
      const pid = cliPid(t.child.pid);
      assert.ok(pid, 'found the TUI pid'); process.kill(pid, how);
    }
    assert.ok(await until(() => /\x1b\[\?2004l/.test(t.since(k)), 15000), `${how}: bracketed paste off on exit`);
    t.stop();
  } } finally { m.stop(); }
});

test('B41: paste parser — markers stripped, any length, split reads, stray end marker, timeout flush', async () => {
  const { PasteParser } = await import('../dist/tui/paste.js');
  const p = new PasteParser();
  assert.deepEqual(p.feed('ab\x1b[200~y\x1b[201~c'), [{ text: 'ab', paste: false }, { text: 'y', paste: true }, { text: 'c', paste: false }]);
  assert.deepEqual(p.feed('\x1b[20'), []);
  assert.deepEqual(p.feed('0~a\r'), []);
  assert.deepEqual(p.feed('more\x1b[2'), []);
  assert.deepEqual(p.feed('01~'), [{ text: 'a\rmore', paste: true }]);
  assert.deepEqual(p.feed('x\x1b[201~y'), [{ text: 'xy', paste: false }]);
  assert.deepEqual(p.feed('\x1b'), [{ text: '\x1b', paste: false }], 'a lone Esc is a key, not held');
  const big = 'z'.repeat(100000);
  assert.deepEqual(p.feed(`\x1b[200~${big}\x1b[201~`), [{ text: big, paste: true }]);
  p.feed('\x1b[200~half');
  assert.deepEqual(p.flush(), [{ text: 'half', paste: true }]);
});
