// Runs the test suite with TMPDIR set to a fresh folder, then reports and deletes whatever is left there.
// Every test file deletes its own bs-* temp folder on exit, and no bscode run may leave the agent
// backend's dsh-* folders behind (v0.2.17): a bs-* or dsh-* leftover here fails the run.
// Other entries (BS's own temp area bscode-<uid> with the shared spill root, a native-addon cache) are listed.
//
// v0.2.50: each file runs in its own process group with a per-test timeout and a hard limit per file, several
// at a time. A hung file is killed with everything it started (TUIs, pty helpers, mock servers) and counted as
// failed, so a run always ends. One line is printed per file as soon as it finishes, with the failing tests and
// their first error lines, so progress is visible while the run goes.
//
//   node scripts/test.mjs [files…]   env: BS_TEST_JOBS (default 6), BS_TEST_FILE_MS (default 300000)
import { mkdtempSync, readdirSync, rmSync } from 'node:fs';
import { tmpdir, availableParallelism } from 'node:os';
import { join } from 'node:path';
import { spawn } from 'node:child_process';

const base = mkdtempSync(join(tmpdir(), 'bs-testrun-'));
const args = process.argv.slice(2);
const files = (args.length ? args : readdirSync('test').filter((f) => f.endsWith('.test.mjs')).map((f) => join('test', f))).sort();
const JOBS = Number(process.env.BS_TEST_JOBS) || Math.min(6, availableParallelism());
const FILE_MS = Number(process.env.BS_TEST_FILE_MS) || 300_000;
const TEST_MS = 150_000;
const env = { ...process.env, TMPDIR: base, TMP: base, TEMP: base };
const started = Date.now();
const results = [];

function killGroup(child) {
  try { process.kill(-child.pid, 'SIGTERM'); } catch { /* gone */ }
  setTimeout(() => { try { process.kill(-child.pid, 'SIGKILL'); } catch { /* gone */ } }, 2000).unref();
}

function runFile(file) {
  return new Promise((done) => {
    const t0 = Date.now();
    const child = spawn(process.execPath, ['--test', `--test-timeout=${TEST_MS}`, '--test-reporter=tap', file], { env, detached: true, stdio: ['ignore', 'pipe', 'pipe'] });
    let out = '';
    child.stdout.on('data', (b) => { out += b; });
    child.stderr.on('data', (b) => { out += b; });
    let hung = false;
    const timer = setTimeout(() => { hung = true; killGroup(child); }, FILE_MS);
    child.on('close', (code) => {
      clearTimeout(timer);
      // Whatever the file started and left (a TUI, a pty helper, a mock server) goes with it.
      killGroup(child);
      const pass = (out.match(/^# pass (\d+)/m) || [])[1] ?? '?';
      const fail = (out.match(/^# fail (\d+)/m) || [])[1] ?? '?';
      const ok = code === 0 && !hung;
      const secs = ((Date.now() - t0) / 1000).toFixed(0);
      const lines = [`${ok ? 'PASS' : 'FAIL'} ${file}  ${pass} passed, ${fail} failed, ${secs}s${hung ? `  (killed: still running after ${FILE_MS / 1000}s)` : ''}`];
      if (!ok) {
        // The failing tests (TAP "not ok") and the first lines of each error.
        const rows = out.split('\n');
        rows.forEach((r, i) => {
          if (!/^\s*not ok /.test(r) || /# SKIP/.test(r)) return;
          lines.push('  ' + r.trim());
          const err = rows.slice(i + 1, i + 40).filter((x) => /error:|message:|expected:|actual:|operator:|location:/.test(x)).slice(0, 5);
          for (const e of err) lines.push('      ' + e.trim().slice(0, 300));
        });
      }
      console.log(lines.join('\n'));
      results.push({ file, ok });
      done();
    });
  });
}

const queue = [...files];
await Promise.all(Array.from({ length: Math.min(JOBS, queue.length) }, async () => {
  while (queue.length) await runFile(queue.shift());
}));

const failed = results.filter((r) => !r.ok);
let left = [];
try { left = readdirSync(base); } catch { /* gone */ }
const ours = left.filter((n) => n.startsWith('bs-'));
const dsh = left.filter((n) => n.startsWith('dsh-'));
const other = left.filter((n) => !n.startsWith('bs-') && !n.startsWith('dsh-'));
console.log(`# files: ${results.length}, passed: ${results.length - failed.length}, failed: ${failed.length}${failed.length ? ` (${failed.map((f) => f.file).join(', ')})` : ''}, ${((Date.now() - started) / 1000).toFixed(0)}s`);
console.log(`# temp folders left by test files: ${ours.length}${ours.length ? ` (${ours.join(', ')})` : ''}`);
console.log(`# dsh-* folders left by bscode runs: ${dsh.length}${dsh.length ? ` (${dsh.join(', ')})` : ''}`);
console.log(`# other temp entries (deleted now): ${other.length}${other.length ? ` (${other.join(', ')})` : ''}`);
if (base.startsWith(join(tmpdir(), 'bs-testrun-'))) rmSync(base, { recursive: true, force: true });
process.exit(failed.length ? 1 : ours.length || dsh.length ? 1 : 0);
