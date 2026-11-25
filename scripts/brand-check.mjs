#!/usr/bin/env node
// Brand check: BS must not show upstream product or vendor names outside
// the credits and license files. The two forbidden words are spelled from
// parts so this script does not match itself.
import { execFileSync } from 'node:child_process';
import { readFileSync, readdirSync, statSync, existsSync } from 'node:fs';
import { join, relative } from 'node:path';

const root = new URL('..', import.meta.url).pathname;
const words = [['g', 'r', 'o', 'k'], ['x', 'a', 'i']].map((w) => w.join(''));
const re = new RegExp(words.join('|'), 'i');
// Credits and license files are allowed to name upstream projects.
const allowed = (p) => p === 'CREDITS.md' || p === 'NOTICE' || p === 'LICENSE' || p.startsWith('licenses/');
// package-lock.json / npm-shrinkwrap.json carry random base64 integrity hashes; a three-letter
// word can occur in them by chance. Those lines are reported, not failed.
const hashNoise = (p, line) => (p === 'package-lock.json' || p === 'npm-shrinkwrap.json') && /"(integrity|resolved)":/.test(line);

function files() {
  let list = [];
  try { list = execFileSync('git', ['ls-files', '-co', '--exclude-standard'], { cwd: root, encoding: 'utf8' }).split('\n').filter(Boolean); }
  catch { /* not a git checkout */ }
  if (!list.length) {
    const walk = (d) => { for (const e of readdirSync(join(root, d))) { const p = d ? `${d}/${e}` : e; if (['node_modules', '.git'].includes(e)) continue; statSync(join(root, p)).isDirectory() ? walk(p) : list.push(p); } };
    walk('');
  }
  if (existsSync(join(root, 'dist'))) {
    const walk = (d) => { for (const e of readdirSync(join(root, d))) { const p = `${d}/${e}`; statSync(join(root, p)).isDirectory() ? walk(p) : list.push(p); } };
    walk('dist');
  }
  return [...new Set(list)].filter((p) => existsSync(join(root, p)));
}

const hits = []; const ok = []; const noise = [];
for (const p of files()) {
  if (re.test(p)) hits.push(`${p}: (path)`);
  let text; try { text = readFileSync(join(root, p), 'utf8'); } catch { continue; }
  text.split('\n').forEach((line, i) => {
    if (!re.test(line)) return;
    const row = `${p}:${i + 1}: ${line.trim().slice(0, 120)}`;
    if (allowed(p)) ok.push(row); else if (hashNoise(p, line)) noise.push(row); else hits.push(row);
  });
}
console.log(`brand-check: ${ok.length} allowed hit(s) in credits/license files, ${noise.length} hash-noise hit(s), ${hits.length} violation(s)`);
for (const r of ok) console.log(`  allowed  ${r}`);
for (const r of noise) console.log(`  hash     ${r}`);
for (const r of hits) console.log(`  FAIL     ${r}`);
process.exit(hits.length ? 1 : 0);
