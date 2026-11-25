// Round 17 (v0.2.18): web_search and web_fetch through OpenRouter's server tools with the user's
// OpenRouter key (no DeepSeek key, no local fetcher), same model-facing tools; update notes end on the
// installed release's own Integrity block (that test: round17-update.test.mjs).
import { test } from 'node:test';
import assert from 'node:assert/strict';
import { mkdtempSync, mkdirSync, readFileSync, writeFileSync, existsSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { spawn } from 'node:child_process';
import { createServer as netServer } from 'node:net';
import { createServer } from 'node:http';
import { pathToFileURL } from 'node:url';

const root = mkdtempSync(join(tmpdir(), 'bs-r17-'));
process.on('exit', () => { if (root.startsWith(join(tmpdir(), 'bs-r'))) rmSync(root, { recursive: true, force: true, maxRetries: 10, retryDelay: 100 }); });
process.env.BS_HOME = join(root, 'bshome');
process.env.BSCODE_NO_UPDATE_CHECK = '1';
delete process.env.BS_MODEL_VARIANT;
delete process.env.BS_PERMISSION_MODE;
const harness = await import('../dist/harness.js');
const modes = await import('../dist/modes.js');
const cfgm = await import('../dist/config.js');
const PLUGIN = new URL('../harness-plugin/bs-openrouter-web.mjs', import.meta.url).pathname;
const orweb = await import(pathToFileURL(PLUGIN).href);
const CLI = new URL('../dist/cli.js', import.meta.url).pathname;
const MOCK = new URL('./fixtures/mock-llm.mjs', import.meta.url).pathname;
const DUMMY = 'or-test-dummy-not-a-key';

// ---------- mock OpenRouter /responses (server tools) ----------
const SEARCH_BODY = (q) => ({ id: 'gen-1', object: 'response', status: 'completed', output: [
  { type: 'reasoning', content: [{ type: 'reasoning_text', text: 'call it' }] },
  { type: 'openrouter:web_search', id: 'st_1', status: 'completed', action: { type: 'search', query: q, sources: [
    { type: 'url', url: 'https://r17.example.org/a' }, { type: 'url', url: 'https://r17.example.org/b' }] } },
  { type: 'message', role: 'assistant', content: [{ type: 'output_text', text: 'DONE', annotations: [
    { type: 'url_citation', url: 'https://r17.example.org/a', title: 'R17 Page A', content: 'first   result\n\n... snippet A' },
    { type: 'url_citation', url: 'https://r17.example.org/b', title: 'R17 Page B', content: 'snippet B' },
    { type: 'url_citation', url: 'https://r17.example.org/c', title: 'R17 Page C', content: 'snippet C' }] }] }],
  usage: { server_tool_use_details: { tool_calls_requested: 1, tool_calls_executed: 1 } } });
const FETCH_BODY = (url) => ({ id: 'gen-2', object: 'response', status: 'completed', output: [
  { type: 'openrouter:web_fetch', id: 'st_2', status: 'completed', url, title: 'R17 Fetched',
    content: '<!doctype html><html><head><title>R17 Fetched</title></head><body><h1>R17 heading</h1><p>r17-fetched-body-marker</p></body></html>', httpStatus: 200 },
  { type: 'message', role: 'assistant', content: [{ type: 'output_text', text: 'DONE', annotations: [] }] }] });
const FETCH_404 = (url) => ({ output: [{ type: 'openrouter:web_fetch', id: 'st_3', status: 'incomplete', url, httpStatus: 404, error: 'HTTP 404: Not Found' }] });

async function mockOpenRouter(modeOf = () => 'ok') {
  const reqs = [];
  const srv = createServer((req, res) => {
    let b = '';
    req.on('data', (c) => { b += c; });
    req.on('end', () => {
      let j = {};
      try { j = JSON.parse(b || '{}'); } catch { /* empty */ }
      reqs.push({ path: req.url, auth: req.headers.authorization, body: j });
      const send = (code, obj) => { res.writeHead(code, { 'content-type': 'application/json' }); res.end(JSON.stringify(obj)); };
      if (req.url !== '/v1/responses') return send(404, { error: { message: 'not here' } });
      const mode = modeOf(j);
      if (mode === '402') return send(402, { error: { code: 402, message: 'Insufficient credits. Add more using https://openrouter.ai/settings/credits' } });
      if (mode === '429') return send(429, { error: { code: 429, message: 'Provider returned error' } });
      if (mode === 'nocall') return send(200, { output: [{ type: 'message', role: 'assistant', content: [{ type: 'output_text', text: 'I will not', annotations: [] }] }] });
      const tool = j.tools?.[0];
      const input = String(j.input ?? '');
      if (tool?.type === 'openrouter:web_search') return send(200, SEARCH_BODY(input));
      if (tool?.type === 'openrouter:web_fetch') return send(200, mode === '404' ? FETCH_404(input) : mode === 'otherurl' ? FETCH_BODY('https://elsewhere.example.org/') : FETCH_BODY(input));
      send(400, { error: { message: 'no tool' } });
    });
  });
  await new Promise((r) => srv.listen(0, '127.0.0.1', r));
  return { url: `http://127.0.0.1:${srv.address().port}/v1`, reqs, close: () => new Promise((r) => srv.close(r)) };
}

/** The plugin's providers on a fake `web` seam, with a fake credentials service. */
function providers(cfg, key = DUMMY) {
  const reg = {};
  const ctx = {
    web: { registerSearchProvider: (p) => { reg.search = p; }, registerFetchProvider: (p) => { reg.fetch = p; } },
    get: (n) => (n === 'credentials' ? { resolve: async (ref) => (ref === 'BS_KEY_OPENROUTER' && key ? { value: key, source: 'env' } : undefined) } : undefined),
  };
  const saved = process.env.BS_KEY_OPENROUTER;
  delete process.env.BS_KEY_OPENROUTER;
  orweb.apply(ctx, { keyRef: 'BS_KEY_OPENROUTER', model: 'test/web-model', ...cfg });
  if (saved !== undefined) process.env.BS_KEY_OPENROUTER = saved;
  return reg;
}

test('pure mapping: search sources from the server-tool item plus url_citation annotations', () => {
  const r = orweb.mapSearch(SEARCH_BODY('q'), 8);
  assert.deepEqual(r.sources.map((s) => s.url), ['https://r17.example.org/a', 'https://r17.example.org/b', 'https://r17.example.org/c']);
  assert.equal(r.sources[0].title, 'R17 Page A');
  assert.equal(r.sources[0].snippet, 'first result … snippet A');
  assert.equal(r.truncated, false);
  const capped = orweb.mapSearch(SEARCH_BODY('q'), 2);
  assert.equal(capped.sources.length, 2);
  assert.equal(capped.truncated, true);
  assert.throws(() => orweb.mapSearch({ output: [{ type: 'message', content: [{ type: 'output_text', text: 'no', annotations: [] }] }] }, 5), /did not call openrouter:web_search/);
});

test('pure mapping: fetch body, non-2xx as a result, wrong URL refused, private hosts refused', () => {
  const ok = orweb.mapFetch(FETCH_BODY('https://r17.example.org/x'), 'https://r17.example.org/x', 1000);
  assert.equal(ok.statusCode, 200);
  assert.equal(ok.body.kind, 'html');
  assert.match(ok.body.content, /r17-fetched-body-marker/);
  assert.deepEqual(Object.keys(ok).sort(), ['body', 'statusCode', 'truncated', 'url']);
  const cut = orweb.mapFetch(FETCH_BODY('https://r17.example.org/x'), 'https://r17.example.org/x', 20);
  assert.equal(cut.truncated, true);
  assert.equal(cut.body.content.length, 20);
  const nf = orweb.mapFetch(FETCH_404('https://r17.example.org/missing'), 'https://r17.example.org/missing');
  assert.equal(nf.statusCode, 404);
  assert.match(nf.body.content, /HTTP 404/);
  assert.throws(() => orweb.mapFetch(FETCH_BODY('https://elsewhere.example.org/'), 'https://r17.example.org/x'), /instead of/);
  assert.throws(() => orweb.mapFetch({ output: [] }, 'https://r17.example.org/x'), /did not call openrouter:web_fetch/);
  for (const u of ['http://localhost:3000/', 'http://127.0.0.1/', 'http://10.1.2.3/', 'http://192.168.1.1/', 'http://[::1]/', 'file:///etc/passwd', 'http://intranet/', 'https://user:pw@example.com/'])
    assert.throws(() => orweb.checkUrl(u), Error, u);
  assert.equal(orweb.checkUrl('https://example.com/a?b=1').hostname, 'example.com');
});

test('pure mapping: 402/429/401 are honest errors naming the cause; no key never leaks', () => {
  const e402 = orweb.httpError(402, JSON.stringify({ error: { message: 'Insufficient credits.' } }), 'm/x');
  assert.match(e402.message, /out of credits \(402\).*m\/x.*Insufficient credits.*not run/s);
  const e429 = orweb.httpError(429, '{"error":{"message":"Provider returned error"}}', 'm/x');
  assert.match(e429.message, /rate limited \(429\).*web_model/s);
  assert.equal(orweb.httpError(401, '{}').code, 'WEB_PROVIDER_CREDENTIAL_MISSING');
});

test('plugin against a mock OpenRouter: search and fetch requests carry only the one server tool and the OpenRouter key', async () => {
  const m = await mockOpenRouter();
  try {
    const reg = providers({ baseURL: m.url });
    assert.equal(reg.search.id, 'openrouter-web-search');
    assert.equal(reg.fetch.id, 'openrouter-web-fetch');
    assert.equal(reg.search.available(), true);
    const s = await reg.search.search({ query: 'r17 query', maxResults: 5 });
    assert.equal(s.sources.length, 3);
    const f = await reg.fetch.fetch({ url: 'https://r17.example.org/page' });
    assert.equal(f.statusCode, 200);
    assert.match(f.body.content, /r17-fetched-body-marker/);
    assert.equal(m.reqs.length, 2);
    const [rs, rf] = m.reqs;
    for (const r of m.reqs) {
      assert.equal(r.path, '/v1/responses');
      assert.equal(r.auth, `Bearer ${DUMMY}`);
      assert.equal(r.body.model, 'test/web-model');
      assert.equal(r.body.tools.length, 1);
      assert.equal(r.body.max_tool_calls, 1);
    }
    assert.equal(rs.body.tools[0].type, 'openrouter:web_search');
    assert.equal(rs.body.tools[0].parameters.max_results, 5);
    assert.equal(rs.body.input, 'r17 query');
    assert.equal(rf.body.tools[0].type, 'openrouter:web_fetch');
    assert.equal(rf.body.tools[0].parameters.engine, 'openrouter');
    assert.deepEqual(rf.body.tools[0].parameters.allowed_domains, ['r17.example.org']);
    assert.equal(rf.body.input, 'https://r17.example.org/page');
  } finally { await m.close(); }
});

test('plugin: no OpenRouter key, 402, 429 and a model that skips the tool are errors with no fallback request', async () => {
  const m = await mockOpenRouter((j) => (String(j.input).includes('p402') ? '402' : String(j.input).includes('p429') ? '429' : String(j.input).includes('nocall') ? 'nocall' : String(j.input).includes('other') ? 'otherurl' : 'ok'));
  try {
    const none = providers({ baseURL: m.url }, '');
    await assert.rejects(none.search.search({ query: 'x' }), (e) => e.code === 'WEB_PROVIDER_CREDENTIAL_MISSING' && /need an OpenRouter key/.test(e.message) && /No other key/.test(e.message));
    await assert.rejects(none.fetch.fetch({ url: 'https://r17.example.org/' }), /need an OpenRouter key/);
    assert.equal(m.reqs.length, 0, 'no request without a key');
    const reg = providers({ baseURL: m.url });
    await assert.rejects(reg.search.search({ query: 'p402' }), /out of credits \(402\)/);
    await assert.rejects(reg.fetch.fetch({ url: 'https://r17.example.org/p429' }), /rate limited \(429\)/);
    await assert.rejects(reg.search.search({ query: 'nocall' }), /did not call openrouter:web_search/);
    await assert.rejects(reg.fetch.fetch({ url: 'https://r17.example.org/other' }), /instead of/);
    await assert.rejects(reg.fetch.fetch({ url: 'http://127.0.0.1:9/' }), /local or private/);
    assert.equal(m.reqs.length, 4, 'one request per call, no retry or fallback');
    assert.ok(m.reqs.every((r) => !JSON.stringify(r.body).includes(DUMMY)), 'the key is only in the auth header');
  } finally { await m.close(); }
});

const mode = (id) => modes.getMode(id);
const cfgOf = (o = {}) => ({ ...cfgm.DEFAULT_CONFIG, ...o });
test('patch: web tools on = tool-web + dsh web seam pinned to the OpenRouter providers; local fetcher and DeepSeek web plugins off', () => {
  const on = harness.buildPatch(cfgOf({ webTools: true, provider: 'openrouter', model: 'recursive/flint-v1.0:free' }), mode('auto'), '/tmp', true);
  const text = JSON.stringify(on);
  const disabled = on.filter((e) => e.disabled).map((e) => e.id);
  for (const id of ['web-fetch-http', 'web-search-deepseek', 'web-deepseek-api']) assert.ok(disabled.includes(id), id);
  for (const id of ['tool-web', 'web']) assert.ok(!disabled.includes(id), id);
  assert.deepEqual(on.find((e) => e.id === 'web')?.config, { searchProvider: 'openrouter-web-search', fetchProvider: 'openrouter-web-fetch' });
  assert.equal(on.find((e) => e.id === 'tool-web')?.config.fetch, true);
  const ins = on.flatMap((e) => e.insert ?? []).find((e) => e.id === 'bs-openrouter-web');
  assert.ok(ins && ins.name.endsWith('/harness-plugin/bs-openrouter-web.mjs'));
  assert.equal(ins.config.keyRef, 'BS_KEY_OPENROUTER');
  assert.equal(ins.config.model, 'recursive/flint-v1.0:free');
  assert.doesNotMatch(text, /DEEPSEEK_API_KEY|deepseek-official/);
  assert.ok(!/sk-or-/.test(text), 'no key material in the patch');
  assert.deepEqual(Object.keys(ins.config).sort(), ['baseURL', 'keyRef', 'model'], 'only a key reference, never a key');
  // Off when the user turns them off; strict sandbox keeps them off. (On by default for OpenRouter models, round21 tests that.)
  for (const c of [cfgOf({ webTools: false }), cfgOf({ webTools: true, sandbox: 'strict' })]) {
    const p = harness.buildPatch(c, mode('auto'), '/tmp', true);
    const d = p.filter((e) => e.disabled).map((e) => e.id);
    for (const id of ['tool-web', 'web', 'web-fetch-http']) assert.ok(d.includes(id), id);
    assert.ok(!p.flatMap((e) => e.insert ?? []).some((e) => e.id === 'bs-openrouter-web'));
  }
});

test('web model: web_model wins; else your OpenRouter model; on a BYO provider the default free model', () => {
  assert.equal(harness.webModelFor(cfgOf({ webModel: 'a/b', provider: 'openrouter', model: 'x/y' })), 'a/b');
  assert.equal(harness.webModelFor(cfgOf({ provider: 'openrouter', model: 'x/y:free' })), 'x/y:free');
  assert.equal(harness.webModelFor(cfgOf({ provider: 'mybyo', model: 'local-1' })), cfgm.DEFAULT_CONFIG.model);
  assert.match(harness.webStatus(cfgOf({ webTools: true }), false), /no OpenRouter key/);
  assert.match(harness.webStatus(cfgOf({ webTools: true }), true), /ON via OpenRouter/);
  assert.match(harness.webStatus(cfgOf({ webTools: true, sandbox: 'strict' }), true), /strict/);
  assert.match(harness.webStatus(cfgOf({ webTools: false }), true), /^off/);
  assert.equal(cfgm.findSetting('web_model')?.field, 'webModel');
});

// ---------- end to end: bscode -p on a BYO mock model, web tools through the mock OpenRouter ----------
// A random port below the OS's ephemeral range: a port from listen(0), once closed, can be handed to another
// test file's listen(0) before our mock binds it, and its requests then reach the wrong server.
const freePort = () => new Promise((res, rej) => { const one = (n) => { const p = 20000 + Math.floor(Math.random() * 28000); const s = netServer(); s.once('error', () => (n ? one(n - 1) : rej(new Error('no free port')))); s.listen(p, '127.0.0.1', () => s.close(() => res(p))); }; one(20); });
async function mockLlm() {
  const port = await freePort();
  const dump = join(root, `dump-${port}.json`), log = join(root, `llm-${port}.log`);
  const child = spawn(process.execPath, [MOCK], { env: { ...process.env, MOCK_PORT: String(port), MOCK_MODELS: 'mock-1', MOCK_DUMP: dump, MOCK_LOG: log }, stdio: ['pipe', 'ignore', 'ignore'] });
  for (let i = 0; i < 50; i++) { try { const r = await fetch(`http://127.0.0.1:${port}/v1/models`); if (r.ok) break; } catch { /* not up yet */ } await new Promise((r) => setTimeout(r, 100)); }
  return { url: `http://127.0.0.1:${port}/v1`, dump, log, stop: () => child.kill('SIGTERM') };
}
async function run(llm, or, prompt, { key = DUMMY, extra = {}, args = [] } = {}) {
  const base = mkdtempSync(join(root, 'run-'));
  const home = join(base, 'home'), cwd = join(base, 'proj');
  for (const d of [home, cwd]) mkdirSync(d, { recursive: true });
  assert.ok(home.startsWith(root) && existsSync(home), 'isolated BS_HOME');
  writeFileSync(join(home, 'config.json'), JSON.stringify({ harnessMode: 'standard', provider: 'fakebyo', model: 'mock-1', mode: 'auto', webTools: true, ...extra,
    providers: { fakebyo: { baseURL: llm.url, models: ['mock-1'], keyEnv: 'R17_MOCKKEY' } } }));
  const env = { ...process.env, BS_HOME: home, NO_COLOR: '1', BSCODE_NO_UPDATE_CHECK: '1', R17_MOCKKEY: 'dummy-byo', BS_OPENROUTER_BASE_URL: or.url };
  delete env.OPENROUTER_API_KEY; delete env.BS_OPENROUTER_API_KEY;
  if (key) env.OPENROUTER_API_KEY = key;
  // Async: the mock OpenRouter lives in this process, so its event loop must keep running.
  const r = await new Promise((res) => {
    const c = spawn(process.execPath, [CLI, '-p', prompt, ...args], { cwd, env, stdio: ['ignore', 'pipe', 'pipe'] });
    let stdout = '', stderr = '';
    c.stdout.on('data', (d) => { stdout += d; }); c.stderr.on('data', (d) => { stderr += d; });
    const t = setTimeout(() => c.kill('SIGTERM'), 90000);
    c.on('close', (status) => { clearTimeout(t); res({ status, stdout, stderr }); });
  });
  const dump = existsSync(llm.dump) ? JSON.parse(readFileSync(llm.dump, 'utf8')) : {};
  const toolText = (dump.messages ?? []).filter((m) => m.role === 'tool').map((m) => (typeof m.content === 'string' ? m.content : JSON.stringify(m.content))).join('\n---\n');
  const offered = (dump.tools ?? []).map((t) => t.function?.name ?? t.name);
  return { ...r, toolText, offered };
}

test('e2e: BYO provider + OpenRouter key: the model gets web_search and web_fetch; both run through OpenRouter', async () => {
  const llm = await mockLlm(); const or = await mockOpenRouter();
  try {
    const r = await run(llm, or, '@tool web_search {"queries":["r17 e2e"]} @tool web_fetch {"url":"https://r17.example.org/page"}');
    assert.equal(r.status, 0, r.stderr + r.stdout);
    assert.ok(r.offered.includes('web_search') && r.offered.includes('web_fetch'), r.offered.join(','));
    assert.match(r.toolText, /External web content follows/);
    assert.match(r.toolText, /\[R17 Page A\]\(https:\/\/r17\.example\.org\/a\)/);
    assert.match(r.toolText, /r17-fetched-body-marker/);
    assert.match(r.toolText, /# R17 heading/);
    assert.equal(or.reqs.length, 2);
    assert.ok(or.reqs.every((q) => q.auth === `Bearer ${DUMMY}`));
    assert.deepEqual(or.reqs.map((q) => q.body.tools[0].type).sort(), ['openrouter:web_fetch', 'openrouter:web_search']);
    assert.ok(or.reqs.every((q) => q.body.model === cfgm.DEFAULT_CONFIG.model), 'BYO main provider: default free web model');
  } finally { llm.stop(); await or.close(); }
});

test('e2e: no OpenRouter key: a clear tool error, nothing sent; 402: honest error, no fallback fetch', async () => {
  const llm = await mockLlm(); const or = await mockOpenRouter((j) => (j.tools?.[0]?.type === 'openrouter:web_fetch' ? '402' : 'ok'));
  try {
    const nk = await run(llm, or, '@tool web_search {"queries":["r17 nokey"]}', { key: '' });
    assert.match(nk.toolText, /need an OpenRouter key/);
    assert.equal(or.reqs.length, 0);
    const p = await run(llm, or, '@tool web_fetch {"url":"https://r17.example.org/paid"}');
    assert.match(p.toolText, /out of credits \(402\)/);
    assert.doesNotMatch(p.toolText, /r17-fetched-body-marker/);
    assert.equal(or.reqs.length, 1, 'one OpenRouter request, no retry, no local fetch');
  } finally { llm.stop(); await or.close(); }
});

test('e2e: ASK mode asks before web tools (headless declines with a hint); a deny rule blocks them', async () => {
  const llm = await mockLlm(); const or = await mockOpenRouter();
  try {
    const a = await run(llm, or, '@tool web_search {"queries":["r17 ask"]}', { extra: { mode: 'default' } });
    assert.match(a.stderr, /declined "ASK mode: search or fetch the web \(through OpenRouter\)\? r17 ask"/);
    assert.match(a.stderr, /--allow "WebSearch"/);
    assert.equal(or.reqs.length, 0);
    const d = await run(llm, or, '@tool web_fetch {"url":"https://r17.example.org/denied"}', { args: ['--deny', 'WebFetch'] });
    assert.match(d.toolText, /blocked by your deny rule "WebFetch"/);
    assert.equal(or.reqs.length, 0, d.stderr + d.toolText);
  } finally { llm.stop(); await or.close(); }
});
