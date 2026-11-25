/**
 * OpenRouter web providers for the harness's model-facing `web_search` and `web_fetch` tools.
 *
 * The tools themselves (names, schemas, output text) stay the harness's own (`tool-web`); this
 * plugin only registers the two providers behind them on the `web` seam:
 *   - `openrouter-web-search`: one OpenRouter Responses call whose only tool is the
 *     `openrouter:web_search` server tool. Sources come from the `openrouter:web_search` output
 *     item (`action.sources`) joined with the `url_citation` annotations (title + excerpt).
 *   - `openrouter-web-fetch`: one Responses call whose only tool is `openrouter:web_fetch`
 *     (engine `openrouter` by default: OpenRouter fetches the page itself, no third-party engine),
 *     restricted to the requested host. The page comes from the `openrouter:web_fetch` output item.
 * Both use the user's OpenRouter key (credential ref BS_KEY_OPENROUTER), whatever the chat
 * provider is. No other credential is ever read. Errors (402 credits, 429 rate limit, no key, the
 * relay model not calling the tool) surface as tool errors; there is no fallback to a local fetch.
 */
let WebError;
try { ({ WebError } = await import('@deepseek-ai/dsh-web')); } catch { WebError = undefined; }

export const name = 'bs-openrouter-web';
export const inject = ['web'];

export const SEARCH_ID = 'openrouter-web-search';
export const FETCH_ID = 'openrouter-web-fetch';
const UA = 'bscode-web';

function webError(message, code = 'WEB_PROVIDER_ERROR') {
  if (WebError) return new WebError(message, code);
  return Object.assign(new Error(message), { code });
}

/** Hosts OpenRouter cannot reach (and that should not leave the machine as a URL). Pure; exported for tests. */
export function blockedHost(host) {
  const h = String(host).toLowerCase().replace(/^\[|\]$/g, '');
  if (!h || h === 'localhost' || h.endsWith('.localhost') || h.endsWith('.local') || h.endsWith('.internal') || !h.includes('.') && !h.includes(':')) return true;
  if (/^(127|10|0)\./.test(h) || /^169\.254\./.test(h) || /^192\.168\./.test(h) || /^172\.(1[6-9]|2\d|3[01])\./.test(h) || /^100\.(6[4-9]|[7-9]\d|1[01]\d|12[0-7])\./.test(h)) return true;
  if (h === '::1' || h === '::' || /^f[cd][0-9a-f]{2}:/.test(h) || /^fe80:/.test(h) || /^::ffff:/.test(h)) return true;
  return false;
}

/** Validate and normalise a fetch URL. Pure; exported for tests. */
export function checkUrl(raw) {
  let u;
  try { u = new URL(String(raw)); } catch { throw webError(`web_fetch needs an absolute http(s) URL, got "${String(raw).slice(0, 200)}"`, 'WEB_PROVIDER_ERROR'); }
  if (u.protocol !== 'http:' && u.protocol !== 'https:') throw webError(`web_fetch only fetches http(s) URLs (got ${u.protocol})`);
  if (u.username || u.password) throw webError('web_fetch does not send credentials in URLs');
  if (blockedHost(u.hostname)) throw webError(`web_fetch goes through OpenRouter, which cannot reach local or private hosts (${u.hostname})`);
  return u;
}

const sameUrl = (a, b) => {
  const n = (s) => { try { const u = new URL(s); u.hash = ''; return u.href.replace(/\/$/, ''); } catch { return String(s); } };
  return n(a) === n(b);
};

/** Collapse an excerpt to one short snippet line. */
export function snippetOf(text, max = 400) {
  const t = String(text ?? '').replace(/\s+/g, ' ').replace(/(\s*\.\.\.\s*)+/g, ' … ').trim();
  return t.length > max ? t.slice(0, max - 1).trimEnd() + '…' : t;
}

/** Map a Responses body to a WebSearchResult. Pure; exported for tests. */
export function mapSearch(body, maxResults) {
  const output = Array.isArray(body?.output) ? body.output : [];
  const calls = output.filter((o) => o?.type === 'openrouter:web_search');
  const cites = new Map();
  for (const o of output) {
    if (o?.type !== 'message') continue;
    for (const c of o.content ?? []) for (const a of c?.annotations ?? []) {
      if (a?.type === 'url_citation' && typeof a.url === 'string' && a.url && !cites.has(a.url)) cites.set(a.url, a);
    }
  }
  if (!calls.length && !cites.size) throw webError('OpenRouter returned no web_search results: the relay model did not call openrouter:web_search (try another web_model)');
  const failed = calls.find((c) => c.status === 'failed' && c.error);
  const seen = new Set();
  const sources = [];
  const add = (url, title) => {
    if (typeof url !== 'string' || !url || seen.has(url)) return;
    seen.add(url);
    const a = cites.get(url);
    const t = title ?? a?.title;
    const snip = a?.content ? snippetOf(a.content) : '';
    sources.push({ url, ...(t ? { title: String(t) } : {}), ...(snip ? { snippet: snip } : {}) });
  };
  for (const c of calls) for (const s of c?.action?.sources ?? []) add(s?.url, s?.title);
  for (const [url, a] of cites) add(url, a.title);
  if (!sources.length && failed) throw webError(`OpenRouter web_search failed: ${String(failed.error).slice(0, 300)}`);
  const cap = Number.isInteger(maxResults) && maxResults > 0 ? maxResults : sources.length;
  return { sources: sources.slice(0, cap), truncated: sources.length > cap };
}

const looksHtml = (s) => /^\s*(<!doctype html|<html[\s>]|<head[\s>]|<body[\s>])/i.test(s) || /<\/(html|body|div|p)>/i.test(s.slice(0, 20000));

/** Map a Responses body to a WebFetchResult. Pure; exported for tests. */
export function mapFetch(body, url, maxChars) {
  const output = Array.isArray(body?.output) ? body.output : [];
  const calls = output.filter((o) => o?.type === 'openrouter:web_fetch');
  if (!calls.length) throw webError('OpenRouter returned no web_fetch result: the relay model did not call openrouter:web_fetch (try another web_model)');
  const item = calls.find((c) => sameUrl(c.url, url)) ?? calls[0];
  if (!sameUrl(item.url, url)) throw webError(`the relay model fetched ${String(item.url).slice(0, 200)} instead of ${url}; not returning it`);
  const status = Number.isInteger(item.httpStatus) ? item.httpStatus : undefined;
  if (typeof item.content === 'string' && item.content.length) {
    const cap = Number.isInteger(maxChars) && maxChars > 0 ? maxChars : Infinity;
    const content = item.content.length > cap ? item.content.slice(0, cap) : item.content;
    return { url, statusCode: status ?? 200, body: { kind: looksHtml(content) ? 'html' : 'text', content }, truncated: item.content.length > cap };
  }
  // A non-2xx page is a result, not an error (same contract as the harness's own fetchers).
  if (status !== undefined) return { url, statusCode: status, body: { kind: 'text', content: String(item.error ?? `HTTP ${status}`) }, truncated: false };
  throw webError(`OpenRouter web_fetch failed for ${url}: ${String(item.error ?? item.status ?? 'no content').slice(0, 300)}`);
}

/** Honest error for a non-2xx OpenRouter response (no retry, no fallback). Pure; exported for tests. */
export function httpError(status, text, model) {
  let msg = '';
  try { const j = JSON.parse(text); msg = String(j?.error?.message ?? ''); } catch { msg = String(text ?? '').slice(0, 200); }
  const m = model ? ` (web model ${model})` : '';
  if (status === 401) return webError(`OpenRouter rejected the key (401)${m}: check it with \`bscode login --status\``, 'WEB_PROVIDER_CREDENTIAL_MISSING');
  if (status === 402) return webError(`OpenRouter: out of credits (402)${m}. ${msg || 'Add credits at https://openrouter.ai/settings/credits'} Web search/fetch were not run.`);
  if (status === 429) return webError(`OpenRouter: rate limited (429)${m}${msg ? `: ${msg}` : ''}. Wait and retry, or set web_model to another model. Web search/fetch were not run.`);
  return webError(`OpenRouter web request failed: HTTP ${status}${m}${msg ? `: ${msg}` : ''}`);
}

export function apply(ctx, config = {}) {
  const baseURL = String(config.baseURL ?? 'https://openrouter.ai/api/v1').replace(/\/+$/, '');
  const keyRef = String(config.keyRef ?? 'BS_KEY_OPENROUTER');
  const model = String(config.model ?? '');
  const searchEngine = config.searchEngine ? String(config.searchEngine) : undefined;
  const fetchEngine = String(config.fetchEngine ?? 'openrouter');
  const maxFetchChars = Number.isInteger(config.maxFetchChars) ? config.maxFetchChars : 400000;

  const key = async () => {
    let cred;
    // ctx.get reads the optional service without declaring it in `inject` (property access would throw).
    try { cred = ctx.get?.('credentials'); } catch { cred = undefined; }
    let v;
    if (cred && typeof cred.resolve === 'function') v = (await cred.resolve(keyRef))?.value;
    v ??= process.env[keyRef];
    if (!v) throw webError('web_search and web_fetch run through OpenRouter and need an OpenRouter key; none is set. Add one with `bscode login openrouter` (or export OPENROUTER_API_KEY). No other key is used.', 'WEB_PROVIDER_CREDENTIAL_MISSING');
    return v;
  };

  const call = async (body, signal) => {
    const k = await key();
    let res;
    try {
      res = await fetch(`${baseURL}/responses`, {
        method: 'POST', redirect: 'error',
        headers: { authorization: `Bearer ${k}`, 'content-type': 'application/json', accept: 'application/json', 'user-agent': UA, 'x-title': 'BS' },
        body: JSON.stringify(body), ...(signal ? { signal } : {}),
      });
    } catch (err) {
      if (signal?.aborted) throw signal.reason ?? err;
      throw webError(`OpenRouter web request failed: ${String(err?.message ?? err).replaceAll(k, '***')}`);
    }
    const text = await res.text();
    if (!res.ok) throw httpError(res.status, text.replaceAll(k, '***'), body.model);
    let json;
    try { json = JSON.parse(text); } catch { throw webError('OpenRouter returned a non-JSON web response'); }
    if (json?.error) throw webError(`OpenRouter web request failed: ${String(json.error.message ?? json.error.code ?? 'error').slice(0, 300)}`);
    return json;
  };

  const base = (instructions, input, tool) => ({
    model, instructions, input, tools: [tool], tool_choice: 'required', max_tool_calls: 1,
    max_output_tokens: 2048, reasoning: { effort: 'low' }, store: false,
  });

  ctx.web.registerSearchProvider({
    id: SEARCH_ID,
    available: () => !!model,
    async search(request, signal) {
      const n = Math.min(25, Math.max(1, Number(request.maxResults) || 8));
      const tool = { type: 'openrouter:web_search', parameters: { max_results: n, max_uses: 1, ...(searchEngine ? { engine: searchEngine } : {}) } };
      const body = await call(base('You are a search relay. Call the web_search tool exactly once with the exact query the user gives, then reply DONE. Do not answer the query yourself.', String(request.query), tool), signal);
      return mapSearch(body, n);
    },
  });
  ctx.web.registerFetchProvider({
    id: FETCH_ID,
    available: () => !!model,
    async fetch(request, signal) {
      const u = checkUrl(request.url);
      const tool = { type: 'openrouter:web_fetch', parameters: { engine: fetchEngine, max_uses: 1, allowed_domains: [u.hostname] } };
      const body = await call(base('You are a fetch relay. Call the web_fetch tool exactly once with the exact URL the user gives (character for character), then reply DONE. Do not summarise the page.', u.href, tool), signal);
      return mapFetch(body, u.href, maxFetchChars);
    },
  });
}
