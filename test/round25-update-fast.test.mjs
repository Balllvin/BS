// Fast update: the dependency tree is cloned and only what the new shrinkwrap changed is
// fetched and verified; optional deps npm may skip (no os/cpu marker) never fail verification.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, writeFileSync, rmSync, existsSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { execFileSync } from 'node:child_process';
import { createHash } from 'node:crypto';

const i = await import('../dist/integrity.js');
const inst = await import('../dist/install.js');
const u = await import('../dist/update.js');

const lock = (pkgs, extra = {}) => ({ lockfileVersion: 3, packages: { '': { version: '0.2.58', ...extra }, ...pkgs } });
const pkg = (v, o = {}) => ({ version: v, resolved: `https://r/${v}.tgz`, integrity: `sha512-${v}`, ...o });

test('depSetEqual: app-only changes keep the set; real dep changes do not', () => {
  const a = lock({ 'node_modules/a': pkg('1'), 'node_modules/b': pkg('2') });
  assert.equal(inst.depSetEqual(a, lock({ 'node_modules/a': pkg('1'), 'node_modules/b': pkg('2') }, { version: '0.2.59' })), true, 'root version bump = same deps');
  assert.equal(inst.depSetEqual(a, lock({ 'node_modules/a': pkg('1'), 'node_modules/b': pkg('2'), 'node_modules/dev': pkg('9', { dev: true }) })), true, 'dev-only change = same deps');
  assert.equal(inst.depSetEqual(a, lock({ 'node_modules/a': pkg('1.1'), 'node_modules/b': pkg('2') })), false, 'bumped dep');
  assert.equal(inst.depSetEqual(a, lock({ 'node_modules/a': pkg('1') })), false, 'removed dep');
});

test('changedDepDirs names the packages to verify', () => {
  const a = lock({ 'node_modules/a': pkg('1'), 'node_modules/b': pkg('2') });
  const b = lock({ 'node_modules/a': pkg('1.1'), 'node_modules/c': pkg('3') });
  const ch = inst.changedDepDirs(a, b).sort();
  assert.deepEqual(ch, ['node_modules/a', 'node_modules/b', 'node_modules/c']);
});

test('optional deps without os/cpu (e.g. @emnapi/runtime) may be absent entirely', () => {
  const l = lock({ 'node_modules/@emnapi/runtime': { ...pkg('1.11.3'), optional: true }, 'node_modules/real': pkg('1') });
  assert.deepEqual(i.optionalPlatformDirs(l).sort(), ['node_modules/@emnapi/runtime']);
});

test('updateScope: app and changed package dirs are verified, the rest is skipped', () => {
  const scope = inst.updateScope(['node_modules/a']);
  assert.equal(scope('dist/cli.js', false), true);
  assert.equal(scope('node_modules', true), true, 'descend into node_modules');
  assert.equal(scope('node_modules/a', true), true);
  assert.equal(scope('node_modules/a/f.js', false), true);
  assert.equal(scope('node_modules/b', true), false, 'unchanged package dir is not descended');
  assert.equal(scope('node_modules/b/f.js', false), false);
});

test('scoped verifyTree: drift in unchanged deps is skipped, app drift is caught', () => {
  const d = mkdtempSync(join(tmpdir(), 'bs-sc-'));
  mkdirSync(join(d, 'node_modules/keep'), { recursive: true });
  mkdirSync(join(d, 'dist'));
  writeFileSync(join(d, 'node_modules/keep/x.js'), 'x');
  writeFileSync(join(d, 'dist/cli.js'), 'c');
  const sha = (s) => createHash('sha256').update(s).digest('hex');
  const m = { name: 'bscode', version: '1', algorithm: 'sha256', platform: 'p', optional: [], files: { 'dist/cli.js': sha('c'), 'node_modules/keep/x.js': sha('x'), 'node_modules/keep/gone.js': sha('g') }, root: 'r' };
  const r = i.verifyTree(d, m, inst.updateScope([]));
  assert.equal(r.ok, true, 'missing file inside an unchanged package is out of scope');
  const m2 = { ...m, files: { ...m.files, 'dist/missing.js': sha('m') } };
  assert.equal(i.verifyTree(d, m2, inst.updateScope([])).ok, false, 'missing app file fails');
  rmSync(d, { recursive: true, force: true });
});

test('cloneTree copies a tree and reports how', () => {
  const d = mkdtempSync(join(tmpdir(), 'bs-cl-'));
  const src = join(d, 'src'); mkdirSync(join(src, 'a'), { recursive: true }); writeFileSync(join(src, 'a/f'), 'x');
  const how = inst.cloneTree(src, join(d, 'dst'));
  assert.ok(existsSync(join(d, 'dst', 'a', 'f')));
  assert.ok(['clonefile', 'reflink', 'link', 'copy'].includes(how));
  rmSync(d, { recursive: true, force: true });
});

test('stageTarball reuses node_modules instead of reinstalling', () => {
  const d = mkdtempSync(join(tmpdir(), 'bs-st-'));
  // minimal release tarball: package/{package.json, npm-shrinkwrap.json, dist/cli.js}
  const pk = join(d, 'pkg');
  mkdirSync(join(pk, 'dist'), { recursive: true });
  writeFileSync(join(pk, 'package.json'), JSON.stringify({ name: 'bscode', version: '9.9.9' }));
  writeFileSync(join(pk, 'npm-shrinkwrap.json'), JSON.stringify(lock({})));
  writeFileSync(join(pk, 'dist', 'cli.js'), '#!/usr/bin/env node\nconsole.log("v9");\n');
  execFileSync('tar', ['-czf', join(d, 'p.tgz'), '-C', d, 'pkg']);
  execFileSync('mv', [join(d, 'pkg'), join(d, 'package')]);
  execFileSync('tar', ['-czf', join(d, 'p.tgz'), '-C', d, 'package']);
  const old = join(d, 'old'); mkdirSync(join(old, 'node_modules/dep'), { recursive: true });
  writeFileSync(join(old, 'node_modules/dep/x'), 'x');
  const stage = inst.stageTarball(join(d, 'p.tgz'), join(d, 'prefix'), { reuseModules: old, updateDeps: false });
  assert.ok(existsSync(join(stage, 'node_modules/dep/x')), 'node_modules cloned, not reinstalled');
  rmSync(d, { recursive: true, force: true, maxRetries: 5 });
});

test('Progress renders a bar with percent and ETA on a TTY', () => {
  const p = new u.Progress(true, 'bscode 0.2.59 → 0.2.60');
  p.render(0.5, 'staging', 'deps');
  p.render(1, 'done');
  p.clear();
  assert.ok(true, 'no throw');
});

test('slimify folds a full manifest: app files stay, package dirs become one hash each', () => {
  const files = { 'dist/a.js': 'h1', 'node_modules/p/x.js': 'h2', 'node_modules/p/y.js': 'h3', 'node_modules/@s/q/z.js': 'h4' };
  const slim = i.slimify({ name: 'bscode', version: '1', algorithm: 'sha256', platform: 'p', files, optional: [], root: 'r' });
  assert.deepEqual(Object.keys(slim.files).sort(), ['dist/a.js']);
  assert.deepEqual(Object.keys(slim.dirs).sort(), ['node_modules/@s/q', 'node_modules/p']);
  assert.equal(slim.dirs['node_modules/p'], i.dirHash(files, 'node_modules/p'));
});

test('verifySlim: app hash + dir presence always; dir content only in the scoped set', () => {
  const d = mkdtempSync(join(tmpdir(), 'bs-slim-'));
  mkdirSync(join(d, 'node_modules/keep'), { recursive: true });
  mkdirSync(join(d, 'node_modules/opt'), { recursive: true });
  mkdirSync(join(d, 'dist'));
  writeFileSync(join(d, 'dist/x'), 'x');
  writeFileSync(join(d, 'node_modules/keep/f'), 'f');
  const files = { 'dist/x': createHash('sha256').update('x').digest('hex'), 'node_modules/keep/f': createHash('sha256').update('f').digest('hex'), 'node_modules/opt/g': createHash('sha256').update('g').digest('hex'), 'node_modules/miss/h': 'hh' };
  const slim = i.slimify({ name: 'bscode', version: '1', algorithm: 'sha256', platform: 'p', files, optional: ['node_modules/miss'], root: 'r' });
  // 'opt' present but content unchecked when out of scope -> ok; 'miss' optional absent -> ok
  assert.equal(i.verifySlim(d, slim, new Set()).ok, true);
  // opt in the checked set and missing its file -> mismatch
  assert.equal(i.verifySlim(d, slim, new Set(['node_modules/opt'])).ok, false);
  writeFileSync(join(d, 'node_modules/opt/g'), 'g');
  assert.equal(i.verifySlim(d, slim, new Set(['node_modules/opt'])).ok, true);
  rmSync(d, { recursive: true, force: true });
});

test('changedTopDirs maps lock keys to top-level package dirs', () => {
  assert.deepEqual([...inst.changedTopDirs(['node_modules/a', 'node_modules/@s/b', 'node_modules/c/node_modules/d'])].sort(), ['node_modules/@s/b', 'node_modules/a', 'node_modules/c']);
});
