// Round 6: reproducible installs, install.sh, rate limits, reasoning, vision, modes, and pickers.
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';

const read = (f) => readFileSync(new URL('../' + f, import.meta.url), 'utf8');

test('bug 1: installs use npm ci from the shipped shrinkwrap, never npm install -g <tgz>', () => {
  for (const f of ['install.sh', 'src/update.ts', 'scripts/release.mjs']) assert.doesNotMatch(read(f), /npm', \['install', '-g'|npm install -g --prefix "\$PREFIX"/, f);
  assert.match(read('install.sh'), /npm ci --omit=dev --ignore-scripts/);
  assert.match(read('src/install.ts'), /'ci', '--omit=dev', '--ignore-scripts'/);
  assert.match(read('scripts/release.mjs'), /stageTarball/);
  assert.doesNotMatch(read('scripts/release.mjs'), /dependencies pinned by the shipped/);
});

test('bug 2: install.sh gives Node fixes, can fetch a private Node 22, uses local assets, stays POSIX sh', async () => {
  const s = read('install.sh');
  assert.match(s, /^#!\/bin\/sh\n/);
  assert.match(s, /nvm install 22 && nvm use 22/);
  assert.match(s, /fnm install 22/);
  assert.match(s, /BSCODE_INSTALL_NODE/);
  assert.match(s, /SHASUMS256\.txt/);
  assert.match(s, /BSCODE_ASSETS/);
  assert.doesNotMatch(s, /\[\[|\$\{[A-Za-z_]+\/\/|^\s*local |^\s*function |^\s*source /m, 'no bashisms');
  const { spawnSync } = await import('node:child_process');
  for (const sh of ['dash', 'bash']) {
    const r = spawnSync(sh, ['-n', new URL('../install.sh', import.meta.url).pathname]);
    if (r.error) continue; // shell not installed
    assert.equal(r.status, 0, `${sh} -n install.sh: ${r.stderr}`);
  }
});

test('bug 3: daily free-model cap is detected, reset shown in local time, raw JSON made readable, clips at words', async () => {
  const m = await import('../dist/models.js');
  const raw = 'Internal error: turn failed: 429: {"message":"Rate limit exceeded: free-models-per-day-high-balance. ","code":429,"metadata":{"headers":{"X-RateLimit-Limit":"1000","X-RateLimit-Remaining":"0","X-RateLimit-Reset":"1792800000000"},"limit_source":"openrouter_free_tier_daily","provider_name":null}}';
  const d = m.dailyFreeLimit(raw);
  assert.deepEqual(d, { limit: 1000, resetMs: 1792800000000 });
  const text = m.readableError(raw);
  assert.match(text, /daily free-model limit \(1000 requests\/day\)/);
  assert.match(text, new RegExp(new Date(1792800000000).toLocaleTimeString('en-GB', { hour: '2-digit', minute: '2-digit' })));
  assert.doesNotMatch(text, /1792800000000|\{"message"/);
  assert.equal(m.dailyFreeLimit('429: {"message":"Rate limit exceeded: limit_rpm/foo"}'), undefined);
  assert.equal(m.readableError('Internal error: turn failed: 503: {"error":{"message":"No endpoints found","code":503}}'), 'HTTP 503: No endpoints found');
  const c = m.clip('recursive/flint-v1.0:free unavailable because the upstream provider returned an error that is quite long indeed and keeps going', 60);
  assert.ok(c.length <= 60 && c.endsWith('…'), c);
  assert.match(c, /\w…$/);
  const h = read('src/harness.ts');
  assert.match(h, /dailySeen && t\.provider === 'openrouter' && t\.model\.endsWith\(':free'\)/);
  assert.match(h, /const wait = daily \? 0/);
});

test('bug 4: a failed fallback chain restores the selected model', () => {
  const h = read('src/harness.ts');
  assert.match(h, /await this\.restoreModel\(origin, 'the fallback chain failed'\)/);
});

test('bug 5: leaving plan defaults to No and safety dialogs ignore input typed before they appeared', () => {
  const a = read('src/tui/App.tsx');
  // v0.2.9: the same box also guards entering always-approve; it reads "No, stay in <mode>".
  const box = a.slice(a.indexOf('const switchMode = useCallback'), a.indexOf('const switchModel = useCallback'));
  assert.match(box, /Leave plan mode for \$\{m\.label\}\?/);
  assert.ok(box.indexOf('label: `No, stay in ${cur.label}`') < box.indexOf('label: `Yes, switch to ${m.label}`'), 'No is the first (preselected) row');
  assert.match(box, /type: 'picker', index: 0, armAt: armAt\(\)/);
  assert.match(a, /modal\.armAt && Date\.now\(\) < modal\.armAt && !key\.escape\) return;/);
  assert.match(a, /type: 'permission', ask, index: Math\.max\(0, deny\), armAt: armAt\(\)/);
  assert.match(a, /export const DIALOG_ARM_MS = [1-9]\d{2,}/);
});

test('bug 6: images on a BYO provider stay on that provider; marked/BS_VISION_MODEL models count as vision', async () => {
  const m = await import('../dist/models.js');
  const { DEFAULT_CONFIG } = await import('../dist/config.js');
  const base = { ...DEFAULT_CONFIG, provider: 'mock', model: 'mock-1', providers: { mock: { baseURL: 'http://x/v1', models: ['mock-1', 'mock-2'] } } };
  assert.deepEqual(m.visionCandidates(base), [], 'no OpenRouter targets for a BYO provider');
  const marked = { ...base, providers: { mock: { ...base.providers.mock, vision: ['mock-2'] } } };
  assert.deepEqual(m.visionCandidates(marked), [{ provider: 'mock', model: 'mock-2' }]);
  assert.equal(m.isVisionModel('mock', 'mock-1', { ...base, visionModel: 'mock:mock-1' }), true);
  assert.equal(m.isVisionModel('mock', 'mock-1', { ...base, visionModel: 'mock-1' }), true);
  assert.match(m.imageRoute(base), /BS could not confirm that mock-1 takes images; the attachment is still sent/);
  const or = { ...DEFAULT_CONFIG, provider: 'openrouter', model: 'deepseek/deepseek-v4.1-flash', visionModel: 'some/model-vl' };
  assert.deepEqual(m.visionCandidates(or)[0], { provider: 'openrouter', model: 'some/model-vl' });
  const h = read('src/harness.ts');
  assert.doesNotMatch(h, /stays selected/);
});

test('bug 7: headless declines say "no approver in headless mode" and exit 3 unless --allow-declines', () => {
  const c = read('src/cli.ts');
  assert.match(c, /no approver in headless mode/);
  assert.match(c, /return declined\.length && !failOnDeclineOff \? 3 : 0;/);
  assert.match(c, /flags\['allow-declines'\]/);
  assert.match(read('src/commands.ts'), /'--allow-declines'/);
});

test('bug 8: one typed line arriving with its Enter in the same chunk submits (tmux send-keys "x" Enter)', () => {
  const a = read('src/tui/App.tsx');
  assert.match(a, /const typedLine = \/\^\[\^\\r\\n\]\+\\r\$\/\.exec\(ch\);/);
  assert.match(a, /return submit\(full\);/);
});

test('bug 9: Shift+Tab ring matches the reference (ask → plan → auto → always-approve); /ask, /default, /dont-ask exist', async () => {
  const m = await import('../dist/modes.js');
  assert.deepEqual(m.CYCLE, ['ask', 'plan', 'auto', 'always-approve']);
  const a = read('src/tui/App.tsx');
  for (const c of ["name: '/ask'", "name: '/dont-ask'", "'/default': '/ask'", "already in plan mode"]) assert.ok(a.includes(c), c);
  const doc = read('COMMANDS.md');
  assert.match(doc, /`\/ask` \(alias `\/default`/);
  assert.match(doc, /`\/dont-ask`/);
});

test('bug 10: /model picker lists Flint and every configured provider, with a live list for BYO', async () => {
  const { modelsFor } = await import('../dist/models.js');
  const { DEFAULT_CONFIG } = await import('../dist/config.js');
  assert.ok(modelsFor('openrouter', DEFAULT_CONFIG).some((m) => m.id === 'recursive/flint-v1.0:free'));
  const a = read('src/tui/App.tsx');
  for (const c of ["value: `__via", '__byolive\\u0000', 'listEndpointModelInfo(pc.baseURL']) assert.ok(a.includes(c), c);
});

test('bug 11: -r matches by id prefix, title prefix, substring, words (any order) and message text', async () => {
  const { mkdtempSync, mkdirSync, writeFileSync, rmSync, utimesSync } = await import('node:fs');
  const { tmpdir } = await import('node:os');
  const { join } = await import('node:path');
  const { execFileSync } = await import('node:child_process');
  const home = mkdtempSync(join(tmpdir(), 'bs-r11-'));
  try {
    const mk = (id, prompt, reply, age) => {
      const d = join(home, 'harness', 'sessions', 'proj', id); mkdirSync(d, { recursive: true });
      const f = join(d, 'session.jsonl');
      writeFileSync(f, [{ type: 'session', id, cwd: '/w' }, { type: 'user/message', data: { source: { kind: 'user' }, content: [{ type: 'text', text: prompt }] } },
        { type: 'assistant/message', data: { message: { content: [{ type: 'text', text: reply }] } } }].map((x) => JSON.stringify(x)).join('\n') + '\n');
      const t = Date.now() / 1000 - age; utimesSync(f, t, t);
    };
    mk('aaaa1111', 'remember the word pelican for later please', 'ok, pelican', 100);
    mk('bbbb2222', 'remember the colour teal', 'noted: zanzibar', 10);
    const code = `const s = await import(${JSON.stringify(new URL('../dist/sessions.js', import.meta.url).href)});
      const r = (q) => { const m = s.findSessionMatches(q); return [m.session?.id ?? '', m.how, m.matches.length].join(':'); };
      console.log(JSON.stringify(['aaaa', 'remember the word', 'pelican later', 'TEAL', 'remember', 'zanzibar', 'nope'].map(r)));`;
    const out = JSON.parse(execFileSync(process.execPath, ['--input-type=module', '-e', code], { env: { ...process.env, BS_HOME: home } }).toString());
    assert.deepEqual(out, ['aaaa1111:id prefix:1', 'aaaa1111:title prefix:1', 'aaaa1111:title words:1', 'bbbb2222:title substring:1', 'bbbb2222:title prefix:2', 'bbbb2222:message text:1', ':none:0']);
  } finally { rmSync(home, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); }
});

test('bug 12: cosmetics (subcommand help, plain piped stderr, BS policy text, cell-safe text, plurals, local export time, no empty sessions)', async () => {
  const { mkdtempSync, mkdirSync, writeFileSync, rmSync, existsSync } = await import('node:fs');
  const { tmpdir } = await import('node:os');
  const { join } = await import('node:path');
  const { execFileSync, spawnSync } = await import('node:child_process');
  const cli = new URL('../dist/cli.js', import.meta.url).pathname;
  const home = mkdtempSync(join(tmpdir(), 'bs-r12-'));
  try {
    const env = { ...process.env, BS_HOME: home, HOME: home, BSCODE_NO_UPDATE_CHECK: '1' };
    delete env.FORCE_COLOR; delete env.NO_COLOR;
    // login --help: that subcommand's usage, no banner, no global flag list.
    const help = execFileSync(process.execPath, [cli, 'login', '--help'], { env }).toString();
    assert.match(help, /^Usage\n  bscode login/);
    assert.doesNotMatch(help, /Options|█/);
    // stderr piped: no colour escapes.
    const r = spawnSync(process.execPath, [cli, '--no-such-flag-xyz', 'hi'], { env, input: '' });
    assert.doesNotMatch(r.stderr.toString(), /\x1b\[/);
    // the harness policy text is rebranded at load time, node_modules untouched
    const pl = await import(new URL('../dist/policy-loader.js', import.meta.url).href);
    assert.equal(pl.rebrandPolicyText('`Current DSH file policy: x. Any available operation enforced by the DSH file sandbox may`'),
      '`Current BS file policy: x. Any available operation enforced by the BS file sandbox may`');
    assert.match(read('src/harness.ts'), /'--import', pathToFileURL\(.*policy-hook\.js/);
    // TUI text: escapes, controls, tabs and lone surrogates never reach a bordered row
    const { cellSafe } = await import(new URL('../dist/tui/lines.js', import.meta.url).href);
    assert.equal(cellSafe('a\x1b[31mb\x1b[0m\tc\r\x07d' + '😀'.slice(0, 1) + 'e😀'), 'ab    cde😀');
    // "1 turn", local export time, empty sessions dropped
    const mk = (id, done) => {
      const d = join(home, 'harness', 'sessions', 'proj', id); mkdirSync(d, { recursive: true });
      writeFileSync(join(d, 'session.jsonl'), [{ type: 'session', id, cwd: '/w', createdAt: Date.UTC(2026, 9, 23, 19, 0, 0) },
        { type: 'user/message', data: { source: { kind: 'user' }, content: [{ type: 'text', text: 'hello ' + id }] } },
        ...(done ? [{ type: 'turn/end', data: { turn: 1, reason: { kind: 'completed' } } }] : [])].map((x) => JSON.stringify(x)).join('\n') + '\n');
      return d;
    };
    mk('one11111', true); mk('zero0000', false);
    const blank = join(home, 'harness', 'sessions', 'proj', 'blank000');
    mkdirSync(blank, { recursive: true });
    writeFileSync(join(blank, 'session.jsonl'), JSON.stringify({ type: 'session', id: 'blank000', cwd: '/w' }) + '\n');
    const list = execFileSync(process.execPath, [cli, 'sessions', 'list', '--all'], { env: { ...env, TZ: 'Europe/Zurich' } }).toString();
    assert.match(list, /one11111.* 1 turn  /);
    const md = execFileSync(process.execPath, [cli, 'export', 'one11111'], { env: { ...env, TZ: 'Europe/Zurich' } }).toString();
    assert.match(md, /- started: 2026-10-23 21:00:00 \S+ \(UTC\+02:00\)/);
    const s = await import(new URL('../dist/sessions.js', import.meta.url).href);
    const code = `const s = await import(${JSON.stringify(new URL('../dist/sessions.js', import.meta.url).href)}); console.log(s.dropEmptySession('one11111'), s.dropEmptySession('zero0000'), s.dropEmptySession('blank000'));`;
    assert.equal(execFileSync(process.execPath, ['--input-type=module', '-e', code], { env }).toString().trim(), 'false false true');
    assert.equal(existsSync(blank), false);
    void s;
    assert.match(read('src/cli.ts'), /noteSession\(h\.sessionId\)/);
  } finally { rmSync(home, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); }
});
