import { existsSync, readFileSync } from 'node:fs';
import { dirname, join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { loadConfig, missingKeyMessage, DEFAULT_CONFIG, DEFAULT_FREE_CHAIN, ROUTING_VARIANTS, paths, writeJson, visionHome, type BsConfig, type ProviderId } from './config.js';
import { OPENROUTER_BASE } from './providers.js';
import { factsOf, specFromOpenRouter, specFromDeclared, shortLabel, resolveLevel, type ReasoningFacts, type ReasoningSpec } from './reasoning.js';

export interface ModelInfo { id: string; name?: string; contextWindow: number; maxTokens: number; vision?: boolean; paid?: boolean }

/** Curated free OpenRouter coding models (tool-calling capable), checked against the live /models on 2026-10-24 (`models --check`). */
export const OPENROUTER_FREE: ModelInfo[] = [
  { id: 'poolside/laguna-s-2.1:free', name: 'Laguna S 2.1 (free)', contextWindow: 262144, maxTokens: 32768 },
  // Recursive Flint 1.0: open-weight MoE (~2.5B active), text only (no image input), tools; live since 2026-10-21.
  { id: 'recursive/flint-v1.0:free', name: 'Recursive Flint 1.0 (free)', contextWindow: 262144, maxTokens: 32768 },
  { id: 'nvidia/nemotron-3-ultra-550b-a55b:free', name: 'Nemotron 3 Ultra (free)', contextWindow: 1000000, maxTokens: 32768 },
  { id: 'nvidia/nemotron-3.5-super-vl:free', name: 'Nemotron 3.5 Super VL (free, vision)', contextWindow: 1000000, maxTokens: 32768, vision: true },
  { id: 'google/gemma-4-31b-it:free', name: 'Gemma 4 31B (free, vision)', contextWindow: 262144, maxTokens: 16384, vision: true },
  { id: 'poolside/laguna-xs-2.1:free', name: 'Laguna XS 2.1 (free)', contextWindow: 262144, maxTokens: 32768 },
  { id: 'google/gemma-4-26b-a4b-it:free', name: 'Gemma 4 26B A4B (free, vision)', contextWindow: 262144, maxTokens: 16384, vision: true },
];

/**
 * DeepSeek models through OpenRouter: the OpenRouter key is enough, no DeepSeek account.
 * OpenRouter lists no :free DeepSeek model as of 2026-10-23; these are paid per token.
 */
export const OPENROUTER_DEEPSEEK: ModelInfo[] = [
  { id: 'deepseek/deepseek-v4-flash', name: 'DeepSeek V4 Flash (paid)', contextWindow: 1048576, maxTokens: 65536, paid: true },
  { id: 'deepseek/deepseek-v4-pro', name: 'DeepSeek V4 Pro (paid)', contextWindow: 1048576, maxTokens: 65536, paid: true },
  { id: 'deepseek/deepseek-v4.1-flash', name: 'DeepSeek V4.1 Flash (paid, vision)', contextWindow: 1048576, maxTokens: 65536, paid: true, vision: true },
];

export const OPENROUTER_CURATED = [...OPENROUTER_FREE, ...OPENROUTER_DEEPSEEK];

/**
 * OpenRouter's reasoning metadata for the curated models and routers, copied from the live /models on
 * 2026-10-24. Used only when no fetched list is cached yet (offline first run); the cached live list wins.
 */
export const OPENROUTER_REASONING_SNAPSHOT: Record<string, ReasoningFacts> = {
  'poolside/laguna-s-2.1:free': { reasoning: { mandatory: false, default_enabled: true }, param: true },
  'recursive/flint-v1.0:free': { reasoning: { mandatory: true }, param: true },
  'nvidia/nemotron-3-ultra-550b-a55b:free': { reasoning: { mandatory: false, default_enabled: true, supports_max_tokens: true, supported_efforts: ['high', 'medium', 'none'], default_effort: 'high' }, param: true },
  'nvidia/nemotron-3.5-super-vl:free': { reasoning: { mandatory: false }, param: true },
  'google/gemma-4-31b-it:free': { reasoning: { mandatory: false, default_enabled: false }, param: true },
  'poolside/laguna-xs-2.1:free': { reasoning: { mandatory: false, default_enabled: true }, param: true },
  'google/gemma-4-26b-a4b-it:free': { reasoning: { mandatory: false, default_enabled: false }, param: true },
  'deepseek/deepseek-v4-flash': { reasoning: { mandatory: false, supported_efforts: ['xhigh', 'high', 'none'], default_effort: 'high' }, param: true },
  'deepseek/deepseek-v4-pro': { reasoning: { mandatory: false, supported_efforts: ['xhigh', 'high', 'none'], default_effort: 'high' }, param: true },
  'deepseek/deepseek-v4.1-flash': { reasoning: { mandatory: false, default_enabled: true, supported_efforts: ['max', 'high', 'low', 'none'], default_effort: 'high' }, param: true },
  'openrouter/free': { param: true },
  'openrouter/auto': { param: true },
};

/** Live OpenRouter model facts cached by `models --live` / the TUI browser. `v: 2` rows carry OpenRouter's reasoning metadata. */
interface ModelCache { at: number; v?: number; models: { id: string; context: number; vision: boolean; tools: boolean; free: boolean; reasoning?: ReasoningFacts }[] }
/** A cached list older than this is refetched before a session starts (best effort; offline keeps the cache, whatever its age). */
export const REASONING_TTL_MS = 24 * 60 * 60 * 1000;
const cacheFile = () => join(paths.cache, 'openrouter-models.json');
function readCache(): ModelCache | undefined {
  try { return existsSync(cacheFile()) ? JSON.parse(readFileSync(cacheFile(), 'utf8')) as ModelCache : undefined; } catch { return undefined; }
}

/** Catalog id for metadata: drop OpenRouter routing suffixes (:nitro/:floor/:exacto/:online), keep :free etc. */
export function catalogId(id: string): string {
  let x = id;
  for (;;) {
    const m = /:(nitro|floor|exacto|online)$/.exec(x);
    if (!m) return x;
    x = x.slice(0, -m[0].length);
  }
}

/** The OpenRouter routing variant a model id already carries ('' if none). */
export function variantOf(id: string): string {
  const m = /:(nitro|floor|exacto)$/.exec(id);
  return m ? m[1] : '';
}

/**
 * The model id BS sends: the selected id plus the configured routing variant on OpenRouter for
 * non-:free models. Ids that already carry a routing suffix are left as typed.
 */
export function wireModel(provider: ProviderId, id: string, variant: string): string {
  if (provider !== 'openrouter' || !variant || !id) return id;
  if (catalogId(id).endsWith(':free')) return id;
  if (variantOf(id) || catalogId(id) !== id) return id;
  if (!(ROUTING_VARIANTS as readonly string[]).includes(variant)) return id;
  return `${id}:${variant}`;
}
/** Why a configured variant is not applied to this model ('' when it is applied or none is set). */
export function variantSkipped(provider: ProviderId, id: string, variant: string): string {
  if (!variant) return '';
  if (provider !== 'openrouter') return `variant :${variant} not used: it is an OpenRouter routing option and ${provider} is a direct provider; sending ${id} as is`;
  if (catalogId(id).endsWith(':free')) return `variant :${variant} not used: ${id} is a :free model and variants only route paid models; sending it as is`;
  return '';
}

export type ImageSupport = 'yes' | 'no' | 'unknown';
/**
 * Can this provider+model take image input?
 * OpenRouter: the live catalog's input_modalities (cache from `models --live`/the model browser,
 * refreshed by `checkImageSupport`), then the curated list. Unknown ids are 'unknown', not a guess.
 * Bring-your-own providers: only what the user marked (`providers vision`, or vision_model naming it).
 */
export function imageSupport(provider: ProviderId, id: string, cfg: BsConfig): ImageSupport {
  if (provider === 'openrouter') {
    const cid = catalogId(id);
    const live = readCache()?.models.find((m) => m.id === cid);
    if (live) return live.vision ? 'yes' : 'no';
    const c = OPENROUTER_CURATED.find((m) => m.id === cid);
    if (c) return c.vision ? 'yes' : 'no';
    return 'unknown';
  }
  const pc = cfg.providers[provider];
  if (pc?.vision?.includes(id)) return 'yes';
  const listed = catalogueInputs(provider, id);
  if (listed?.includes('image')) return 'yes';
  const v = cfg.visionModel ? visionHome(cfg.visionModel, cfg) : undefined;
  if (v && v.provider === provider && v.model === id) return 'yes';
  return listed ? 'no' : 'unknown';
}
export function isVisionModel(provider: ProviderId, id: string, cfg: BsConfig): boolean {
  return imageSupport(provider, id, cfg) === 'yes';
}
/** imageSupport, after fetching the OpenRouter catalog once when the id is not known yet. */
export async function checkImageSupport(provider: ProviderId, id: string, cfg: BsConfig): Promise<ImageSupport> {
  const first = imageSupport(provider, id, cfg);
  if (provider !== 'openrouter' || first !== 'unknown') return first;
  try { await fetchOpenRouterModels(); } catch { return 'unknown'; }
  return imageSupport(provider, id, cfg);
}

/** Parse a target: `model` (on `defaultProvider`) or `provider:model` when the prefix is a known provider. */
export function parseTarget(s: string, cfg: BsConfig, defaultProvider: ProviderId = cfg.provider): FallbackTarget {
  const i = s.indexOf(':');
  if (i > 0) {
    const p = s.slice(0, i);
    if (!p.includes('/') && (p === 'openrouter' || cfg.providers[p])) return { provider: p, model: s.slice(i + 1) };
  }
  return { provider: defaultProvider, model: s };
}

export interface ModelHit { provider: string; id: string }

/** Model ids the harness ships for a provider, when the profile lists the route but no models. */
export function catalogueIds(provider: string): string[] {
  const file = join(dirname(fileURLToPath(import.meta.url)), '..', 'node_modules', '@earendil-works', 'pi-ai', 'dist', 'providers', 'data', `${provider}.json`);
  if (!existsSync(file)) return [];
  const ids: string[] = [];
  const walk = (o: unknown) => {
    if (!o || typeof o !== 'object') return;
    if (!Array.isArray(o) && typeof (o as { id?: unknown }).id === 'string') ids.push((o as { id: string }).id);
    for (const v of Object.values(o as Record<string, unknown>)) walk(v);
  };
  try { walk(JSON.parse(readFileSync(file, 'utf8'))); } catch { return []; }
  return [...new Set(ids)];
}

/** Levels this catalogue model actually sends. A null map entry is not a real level. */
export function catalogueEfforts(provider: string, model: string): string[] | null {
  const file = join(dirname(fileURLToPath(import.meta.url)), '..', 'node_modules', '@earendil-works', 'pi-ai', 'dist', 'providers', 'data', `${provider}.json`);
  if (!existsSync(file)) return null;
  let found: { reasoning?: boolean; thinkingLevelMap?: Record<string, string | null> } | undefined;
  const walk = (o: unknown) => {
    if (found || !o || typeof o !== 'object') return;
    const row = o as { id?: unknown; reasoning?: boolean; thinkingLevelMap?: Record<string, string | null> };
    if (row.id === model) { found = row; return; }
    for (const v of Object.values(o as Record<string, unknown>)) walk(v);
  };
  try { walk(JSON.parse(readFileSync(file, 'utf8'))); } catch { return null; }
  if (!found) return null;
  const map = found.thinkingLevelMap;
  if (!map) return found.reasoning === false ? [] : null;
  return ['off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'].filter((l) => typeof map[l] === 'string');
}

/** Models matching a search, across every provider. Current provider is listed first, then the rest take turns so one catalogue cannot hide the others. */
export function searchModels(q: string, cfg: BsConfig, current = cfg.provider): ModelHit[] {
  const needle = q.trim().toLowerCase();
  const names = [current, 'openrouter', ...Object.keys(cfg.providers)].filter((p, i, a) => p && a.indexOf(p) === i);
  const buckets: ModelHit[][] = [];
  for (const provider of names) {
    const hits: ModelHit[] = [];
    for (const m of modelsFor(provider, cfg)) {
      const hay = `${provider} ${m.id} ${m.name ?? ''}`.toLowerCase();
      if (needle && !hay.includes(needle)) continue;
      hits.push({ provider, id: m.id });
    }
    if (hits.length) buckets.push(hits);
  }
  const out: ModelHit[] = [];
  const seen = new Set<string>();
  while (out.length < 40 && buckets.some((b) => b.length)) {
    for (const bucket of buckets) {
      const hit = bucket.shift();
      if (!hit) continue;
      const key = `${hit.provider}\0${hit.id}`;
      if (seen.has(key)) continue;
      seen.add(key);
      out.push(hit);
      if (out.length >= 40) break;
    }
  }
  return out;
}

const catalogueLimitCache = new Map<string, Map<string, { contextWindow?: number; maxTokens?: number; input?: string[] }>>();
/** Output and context caps from the provider catalogue. A missing row is not a 16k cap. */
function catalogueLimits(provider: string, id: string): { contextWindow?: number; maxTokens?: number; input?: string[] } | null {
  let rows = catalogueLimitCache.get(provider);
  if (!rows) {
    rows = new Map();
    catalogueLimitCache.set(provider, rows);
    const file = join(dirname(fileURLToPath(import.meta.url)), '..', 'node_modules', '@earendil-works', 'pi-ai', 'dist', 'providers', 'data', `${provider}.json`);
    const walk = (o: unknown) => {
      if (!o || typeof o !== 'object') return;
      const row = o as { id?: unknown; contextWindow?: number; maxTokens?: number };
      if (typeof row.id === 'string') rows!.set(row.id, { contextWindow: row.contextWindow, maxTokens: row.maxTokens, input: Array.isArray((row as { input?: unknown }).input) ? (row as { input: string[] }).input : undefined });
      for (const v of Object.values(o as Record<string, unknown>)) walk(v);
    };
    try { if (existsSync(file)) walk(JSON.parse(readFileSync(file, 'utf8'))); } catch { /* no caps */ }
  }
  return rows.get(id) ?? null;
}

function catalogueInputs(provider: string, id: string): string[] | null {
  const row = catalogueLimits(provider, id);
  return row?.input ?? null;
}

export function modelsFor(provider: ProviderId, cfg: BsConfig, live = true): ModelInfo[] {
  const extra = (ids: string[]) => ids.map((id) => {
    const lim = catalogueLimits(provider, id);
    return { id, contextWindow: lim?.contextWindow || 0, maxTokens: lim?.maxTokens || 0, vision: isVisionModel(provider, id, cfg) };
  });
  const uniq = (list: ModelInfo[]) => list.filter((m, i) => list.findIndex((x) => x.id === m.id) === i);
  // Every id BS may send on this provider: selected (+variant), fallbacks, vision model, subagent targets.
  const wanted = referencedTargets(cfg).filter((t) => t.provider === provider).map((t) => t.model);
  if (provider === 'openrouter') {
    // Curated rows win on id (uniq keeps the first). Live rows fill in everything else.
    const list: ModelInfo[] = [...OPENROUTER_CURATED, ...(live ? liveOpenRouter() : []), ...extra(cfg.openrouterModels)];
    for (const f of wanted) if (f && !list.some((m) => m.id === f)) {
      const base = list.find((m) => m.id === catalogId(f));
      list.push(base ? { ...base, id: f, name: base.name ? `${base.name} :${variantOf(f) || 'variant'}` : undefined } : extra([f])[0]);
    }
    return uniq(list);
  }
  const pc = cfg.providers[provider];
  if (!pc) return [];
  const ids = [...(pc.models.length ? pc.models : catalogueIds(provider))];
  for (const f of [...wanted, ...(pc.fallbackModels ?? [])]) if (f && !ids.includes(f)) ids.push(f);
  return uniq(extra(ids));
}

/** Every provider+model BS can send a request to under this config (all user-chosen). */
export function referencedTargets(cfg: BsConfig): FallbackTarget[] {
  const out: FallbackTarget[] = [];
  if (cfg.model) out.push({ provider: cfg.provider, model: cfg.model }, { provider: cfg.provider, model: wireModel(cfg.provider, cfg.model, cfg.modelVariant) });
  // Every variant of the selected model stays known, so a session saved on another variant can resume
  // (BS then selects the current one).
  if (cfg.model) for (const v of ROUTING_VARIANTS) { const w = wireModel(cfg.provider, cfg.model, v); if (w !== cfg.model) out.push({ provider: cfg.provider, model: w }); }
  out.push(...fallbackChain(cfg));
  for (const t of cfg.sessionTargets ?? []) out.push(t as FallbackTarget);
  if (cfg.visionModel) out.push(visionHome(cfg.visionModel, cfg));
  const sm = cfg.subagentModel;
  if (sm?.mode === 'fixed' && sm.model) out.push(parseTarget(sm.model, cfg));
  if (sm?.mode === 'options') for (const o of sm.options ?? []) out.push(parseTarget(o.model, cfg));
  return out.flatMap((t) => [t, { provider: t.provider, model: wireModel(t.provider, t.model, cfg.modelVariant) }]);
}

/** One step of a fallback chain: a provider plus a model id on it. */
export interface FallbackTarget { provider: ProviderId; model: string }

/**
 * The fallback list in force: the user's (or project's) list; else a provider's own
 * fallbackModels; else the free chain while the selected model is an OpenRouter :free model.
 */
export function fallbackList(cfg: BsConfig): { list: string[]; source: 'config' | 'provider' | 'default-free' | 'none' } {
  if (cfg.fallbackModels !== undefined) return { list: cfg.fallbackModels, source: 'config' };
  const pc = cfg.providers[cfg.provider];
  if (cfg.provider !== 'openrouter' && pc?.fallbackModels?.length) return { list: pc.fallbackModels, source: 'provider' };
  if (cfg.provider === 'openrouter' && catalogId(cfg.model).endsWith(':free')) return { list: DEFAULT_FREE_CHAIN, source: 'default-free' };
  return { list: [], source: 'none' };
}

/**
 * Models to try, in order, when the selected one is rate-limited or unavailable: exactly the
 * configured list (plain ids stay on the selected provider; `provider:model` crosses over).
 * Nothing else: no provider is added that the user did not list.
 */
export function fallbackChain(cfg: BsConfig, _hasOpenRouterKey = false): FallbackTarget[] {
  const cur = `${cfg.provider}:${cfg.model}`;
  const seen = new Set<string>([cur]);
  const out: FallbackTarget[] = [];
  for (const s of fallbackList(cfg).list) {
    const t = parseTarget(s, cfg);
    const k = `${t.provider}:${t.model}`;
    if (seen.has(k)) continue;
    seen.add(k); out.push(t);
  }
  return out;
}

/**
 * What a model really takes for reasoning. OpenRouter: its /models metadata (the cached live list, else
 * the recorded snapshot for curated models, else unknown and nothing is sent). Bring-your-own: only what
 * the user declared (`providers reasoning`). Native providers: the harness provider profile.
 */
export function reasoningFor(provider: string, model: string, cfg: BsConfig): ReasoningSpec {
  if (provider === 'openrouter') {
    const cid = catalogId(model);
    const cache = readCache();
    const row = cache?.v === 2 ? cache.models.find((m) => m.id === cid) : undefined;
    if (row?.reasoning) return specFromOpenRouter(row.reasoning, 'openrouter');
    const snap = OPENROUTER_REASONING_SNAPSHOT[cid];
    if (snap) return specFromOpenRouter(snap, 'openrouter-snapshot');
    return specFromOpenRouter(undefined);
  }
  const pc = cfg.providers[provider];
  if (pc?.reasoningLevels?.[model]?.length) return specFromDeclared(true, pc.reasoningLevels[model]);
  const listed = catalogueEfforts(provider, model);
  if (listed) {
    const wire: Record<string, string | null> = {};
    for (const l of listed) wire[l] = l === 'off' ? 'none' : l;
    return listed.length
      ? { kind: 'levels', source: 'harness', levels: listed, wire, defaultLevel: '' }
      : { kind: 'none', source: 'harness', levels: [], wire: false, defaultLevel: '' };
  }
  if (!pc) return { kind: 'unknown', source: 'none', levels: [], wire: false, defaultLevel: '' };
  if (pc.native) return { kind: 'unknown', source: 'harness', levels: [], wire: false, defaultLevel: '' };
  return specFromDeclared(!!pc.reasoning?.includes(model), pc.reasoningLevels?.[model]);
}

/** Whether a model takes a reasoning effort: 'yes' (it lists levels), 'no', or 'unknown' (native provider profile). */
export function takesEffort(provider: string, model: string, cfg: BsConfig): 'yes' | 'no' | 'unknown' {
  const s = reasoningFor(provider, model, cfg);
  if (s.kind === 'levels') return 'yes';
  return s.kind === 'unknown' && s.source === 'harness' ? 'unknown' : 'no';
}

/** The picker label for a model's reasoning, from the same facts BS sends by ('' = nothing to say). */
export function reasoningLabel(provider: string, id: string, cfg: BsConfig, declared?: boolean): string {
  const s = reasoningFor(provider, id, cfg);
  if (s.kind === 'none' && s.source === 'declared' && declared) return 'reasoning (endpoint says; no effort sent until declared)';
  return shortLabel(s);
}

/** The effort BS sends at session start for this config: a level, or '' when no reasoning parameter is sent. */
export function effortSent(cfg: BsConfig): string {
  const s = reasoningFor(cfg.provider, cfg.model, cfg);
  if (s.kind === 'unknown' && s.source === 'harness') return cfg.effort;
  const r = resolveLevel(s, cfg.effort);
  return 'error' in r ? s.defaultLevel : r.level;
}
/** One line on what is sent, e.g. "sends effort high (model default)" or "sends no effort: … takes none". */
export function effortLine(cfg: BsConfig): string {
  const s = reasoningFor(cfg.provider, cfg.model, cfg);
  if (s.kind === 'unknown' && s.source === 'harness') return cfg.effort ? `sends effort ${cfg.effort} if the provider profile lists it` : 'sends the provider profile default';
  const r = resolveLevel(s, cfg.effort);
  if ('error' in r) return `${s.defaultLevel ? `sends its default effort ${s.defaultLevel}` : 'sends no effort'}: reasoning_effort ${cfg.effort} not taken (${cfg.model} ${r.error})`;
  if (!r.level) return 'sends no effort (the model decides)';
  return `sends effort ${r.level}${cfg.effort ? '' : ' (model default)'}`;
}

/** True when an OpenRouter target has no reasoning facts in the cache (or the cache is stale) and BS should fetch before starting. */
export function reasoningDataStale(cfg: BsConfig, now = Date.now()): boolean {
  const ts = referencedTargets(cfg).filter((t) => t.provider === 'openrouter' && t.model);
  if (!ts.length) return false;
  const cache = readCache();
  if (cache?.v !== 2) return true;
  if (now - cache.at > REASONING_TTL_MS) return true;
  return ts.some((t) => !cache.models.some((m) => m.id === catalogId(t.model)));
}

/** Fetch OpenRouter's list when the reasoning facts BS needs are missing or stale. Never throws; offline keeps the cache or snapshot. */
export async function ensureReasoningData(cfg: BsConfig, timeoutMs = 5000): Promise<void> {
  if (!reasoningDataStale(cfg)) return;
  try { await fetchOpenRouterModels(timeoutMs); } catch { /* offline: cache, then snapshot, then unknown (nothing sent) */ }
}

/** The user's chosen vision model as a target (undefined when none is set). */
export function visionTarget(cfg: BsConfig): FallbackTarget | undefined {
  // Older configs hold a bare id: resolve its provider from the id, never from whichever provider is selected now.
  return cfg.visionModel ? visionHome(cfg.visionModel, cfg) : undefined;
}
/** Vision-capable models a user can pick for one image turn (TUI ask): their vision model, then known ones on the same provider. */
export function visionCandidates(cfg: BsConfig): FallbackTarget[] {
  const out: FallbackTarget[] = [];
  const v = visionTarget(cfg);
  if (v) out.push(v);
  if (cfg.provider === 'openrouter') out.push(...OPENROUTER_CURATED.filter((m) => m.vision).map((m) => ({ provider: 'openrouter', model: m.id })));
  else out.push(...(cfg.providers[cfg.provider]?.vision ?? []).map((model) => ({ provider: cfg.provider, model })));
  const seen = new Set<string>();
  return out.filter((t) => { const k = `${t.provider}:${t.model}`; if (seen.has(k) || t.model === cfg.model) return false; seen.add(k); return true; });
}

export function formatTarget(t: FallbackTarget, current: ProviderId): string {
  return t.provider === current ? t.model : `${t.provider}:${t.model}`;
}

export function defaultModelFor(provider: ProviderId, cfg: BsConfig): string {
  if (provider === 'openrouter') return DEFAULT_CONFIG.model;
  return cfg.providers[provider]?.models[0] ?? '';
}

export interface LiveModel { id: string; context: number; vision: boolean; tools: boolean; free: boolean; reasoning?: ReasoningFacts }

/** Cached live catalogue as picker rows. Empty until the first successful refresh. */
function liveOpenRouter(): ModelInfo[] {
  return (readCache()?.models ?? []).map((m) => ({
    id: m.id,
    contextWindow: m.context > 0 ? m.context : 0,
    maxTokens: 0,
    vision: m.vision,
    paid: !m.free,
  }));
}

/** Refresh the OpenRouter catalogue. A failure keeps the last cache. */
export async function refreshOpenRouterModels(): Promise<void> {
  const cached = readCache();
  // ponytail: 10 minutes. A fresh cache is already on screen; don't re-parse the catalogue during boot.
  if (cached && cached.v === 2 && Date.now() - cached.at < 10 * 60 * 1000) return;
  try { await fetchOpenRouterModels(); } catch { /* offline: the last cache, or the curated list, still works */ }
}

/** All OpenRouter models (public endpoint, no key sent). Caches id → vision for capability checks. */
export async function fetchOpenRouterModels(timeoutMs = 15000): Promise<LiveModel[]> {
  const res = await fetch(`${OPENROUTER_BASE.replace(/\/+$/, '')}/models`, { signal: AbortSignal.timeout(timeoutMs) });
  if (!res.ok) throw new Error(`OpenRouter models: HTTP ${res.status}`);
  const body = (await res.json()) as { data: { id: string; context_length?: number; supported_parameters?: string[]; reasoning?: ReasoningFacts['reasoning']; architecture?: { input_modalities?: string[] } }[] };
  if (!Array.isArray(body?.data)) throw new Error('OpenRouter models: unexpected response');
  const models = body.data.map((m) => ({
    id: m.id,
    context: m.context_length ?? 0,
    vision: (m.architecture?.input_modalities ?? []).includes('image'),
    tools: (m.supported_parameters ?? []).includes('tools'),
    free: m.id.endsWith(':free'),
    reasoning: factsOf(m),
  }));
  try { writeJson(cacheFile(), { at: Date.now(), v: 2, models } satisfies ModelCache, 0o600); } catch { /* cache is optional */ }
  return models;
}

/** How a fallback/vision target is billed, for labels: OpenRouter :free (and its free router) vs paid per token; other providers bill your own key. */
export function targetCost(t: { provider: string; model: string }): 'free' | 'paid' | 'your key' {
  if (t.provider !== 'openrouter') return 'your key';
  return catalogId(t.model).endsWith(':free') || t.model === 'openrouter/free' ? 'free' : 'paid';
}

/** Curated and default-chain ids that the live list no longer has (or that lost tool calling). */
export function curatedProblems(live: LiveModel[], chain: string[]): { id: string; problem: string }[] {
  const by = new Map(live.map((m) => [m.id, m]));
  const ids = [...new Set([...OPENROUTER_CURATED.map((m) => m.id), ...chain])];
  const out: { id: string; problem: string }[] = [];
  for (const id of ids) {
    const m = by.get(id);
    if (!m) out.push({ id, problem: 'not on OpenRouter\'s live list' });
    else if (!m.tools) out.push({ id, problem: 'no tool calling on the live list' });
  }
  return out;
}

/** Live list of :free models with tool support from OpenRouter (no key required). */
export async function fetchOpenRouterFree(): Promise<LiveModel[]> {
  return (await fetchOpenRouterModels()).filter((m) => m.free && m.tools);
}

export function isRateLimitOrUnavailable(text: string): boolean {
  return /\b(429|402|503|404)\b|rate.?limit|too many requests|quota|overloaded|no endpoints|unavailable|provider returned error|not a valid model|model not found|no such model/i.test(text);
}

export interface DailyLimit { limit?: number; resetMs?: number }

/** OpenRouter's account-wide daily cap on :free models (every :free model shares it, so walking them is pointless). */
export function dailyFreeLimit(text: string): DailyLimit | undefined {
  if (!/free-models-per-day|openrouter_free_tier_daily/i.test(text)) return undefined;
  const num = (re: RegExp) => { const m = re.exec(text); return m ? Number(m[1]) : undefined; };
  return { limit: num(/X-RateLimit-Limit"?\s*:\s*"?(\d+)/i), resetMs: num(/X-RateLimit-Reset"?\s*:\s*"?(\d{10,})/i) };
}

/** A reset timestamp (epoch ms, or s) as local time, e.g. "02:00 CEST, Sat 24 Oct". */
export function localTime(ms: number, now = Date.now()): string {
  const d = new Date(ms < 1e12 ? ms * 1000 : ms);
  const time = d.toLocaleTimeString('en-GB', { hour: '2-digit', minute: '2-digit', timeZoneName: 'short' });
  const sameDay = d.toDateString() === new Date(now).toDateString();
  return sameDay ? `${time} today` : `${time}, ${d.toLocaleDateString('en-GB', { weekday: 'short', day: 'numeric', month: 'short' })}`;
}

export function dailyLimitMessage(d: DailyLimit): string {
  const cap = d.limit ? ` (${d.limit} requests/day)` : '';
  const reset = d.resetMs ? `; it resets at ${localTime(d.resetMs)}` : '';
  return `OpenRouter's daily free-model limit${cap} is used up for this account${reset}. All :free models share it, so BS did not try the other free fallbacks. ` +
    `Use a paid model (/model or -m), add OpenRouter credits, or use your own provider (bscode providers add).`;
}

/** Turn a raw provider error ("Internal error: turn failed: 429: {json}") into one readable line. */
export function readableError(text: string): string {
  const d = dailyFreeLimit(text);
  if (d) return dailyLimitMessage(d);
  const nk = /no credential for provider route "([^"]+)"/.exec(text);
  if (nk) { try { return missingKeyMessage(nk[1], loadConfig()); } catch { /* fall through */ } }
  const m = /^(?:Internal error: )?(?:turn failed: )?(\d{3}):\s*(\{[\s\S]*\})\s*$/.exec(text.trim());
  if (!m) return text;
  let inner = '';
  try {
    const j = JSON.parse(m[2]) as { message?: string; error?: { message?: string }; metadata?: { raw?: string; provider_name?: string | null } };
    inner = (j.error?.message ?? j.message ?? '').trim();
    if (j.metadata?.raw && typeof j.metadata.raw === 'string') inner += ` (${j.metadata.provider_name ? j.metadata.provider_name + ': ' : ''}${j.metadata.raw.replace(/\s+/g, ' ').slice(0, 200)})`;
  } catch { inner = (/"message"\s*:\s*"([^"]*)"/.exec(m[2])?.[1] ?? '').trim(); }
  return inner ? `HTTP ${m[1]}: ${inner}` : text;
}

/** Shorten to at most `max` characters at a word boundary, with an ellipsis. */
export function clip(s: string, max = 120): string {
  const t = s.replace(/\s+/g, ' ').trim();
  if (t.length <= max) return t;
  const cut = t.slice(0, max - 1);
  const sp = cut.lastIndexOf(' ');
  return (sp > max * 0.6 ? cut.slice(0, sp) : cut).replace(/[\s,;:(]+$/, '') + '…';
}

/** What happens to an image with the selected model, for notices ('' when it takes images). */
export function imageRoute(cfg: BsConfig): string {
  const sup = imageSupport(cfg.provider, cfg.model, cfg);
  if (sup === 'yes') return '';
  const what = sup === 'unknown' ? `BS could not confirm that ${cfg.model} takes images` : `${cfg.model} has no image input in its catalogue`;
  return `${what}; the attachment is still sent`;
}
