#!/usr/bin/env node
// Brand check: BS must not show upstream product or vendor names outside
// the credits and license files. The two forbidden words are spelled from
// parts so this script does not match itself.
import { execFileSync } from 'node:child_process';
import { readFileSync, readdirSync, statSync, existsSync } from 'node:fs';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';

const root = fileURLToPath(new URL('..', import.meta.url));
const words = [['g', 'r', 'o', 'k'], ['x', 'a', 'i']].map((w) => w.join(''));
const re = new RegExp(words.join('|'), 'i');
const allowed = (p) => p === 'CREDITS.md' || p === 'NOTICE' || p === 'LICENSE' || p.startsWith('licenses/');
const hashNoise = (p, line) => p === 'Cargo.lock' && /^checksum\s*=/.test(line.trim());

function files() {
  let list = [];
  try {
    list = execFileSync('git', ['ls-files', '-co', '--exclude-standard'], { cwd: root, encoding: 'utf8' })
      .split('\n')
      .filter(Boolean);
  } catch { /* not a git checkout */ }
  if (!list.length) {
    const walk = (d) => {
      for (const e of readdirSync(join(root, d))) {
        const p = d ? `${d}/${e}` : e;
        if (['node_modules', '.git', 'target'].includes(e)) continue;
        statSync(join(root, p)).isDirectory() ? walk(p) : list.push(p);
      }
    };
    walk('');
  }
  return [...new Set(list)].filter((p) => !p.startsWith('target/') && existsSync(join(root, p)));
}

const hits = [];
const ok = [];
const noise = [];
for (const p of files()) {
  if (re.test(p)) hits.push(`${p}: (path)`);
  let text;
  try {
    const buf = readFileSync(join(root, p));
    if (buf.includes(0)) continue;
    text = buf.toString('utf8');
  } catch { continue; }
  text.split('\n').forEach((line, i) => {
    if (!re.test(line)) return;
    const row = `${p}:${i + 1}: ${line.trim().slice(0, 120)}`;
    if (allowed(p)) ok.push(row);
    else if (hashNoise(p, line)) noise.push(row);
    else hits.push(row);
  });
}
console.log(`brand-check: ${ok.length} allowed hit(s) in credits/license files, ${noise.length} hash-noise hit(s), ${hits.length} violation(s)`);
for (const r of ok) console.log(`  allowed  ${r}`);
for (const r of noise) console.log(`  hash     ${r}`);
for (const r of hits) console.log(`  FAIL     ${r}`);
process.exit(hits.length ? 1 : 0);
