/**
 * Model providers. OpenRouter is the one built-in provider and the only key BS needs:
 * every model (including DeepSeek, Anthropic, OpenAI and Google models) is reachable
 * through it. Other OpenAI-compatible endpoints are optional extras, added from a preset
 * or any base URL; they never replace or gate the OpenRouter path.
 */
import { createConnection } from 'node:net';

export interface Preset {
  id: string;
  label: string;
  /** OpenAI-compatible base URL (ends in /v1 or the vendor's equivalent). */
  baseURL?: string;
  /** Conventional env var names for this vendor's key, checked after BS_<NAME>_API_KEY. */
  keyEnv: string[];
  /** Local servers (Ollama, LM Studio) need no key. */
  noKey?: boolean;
  /** Probe this TCP port on 127.0.0.1 to auto-detect a local server. */
  localPort?: number;
  /** Served through the OpenRouter key; nothing to add. */
  viaOpenRouter?: string;
  note?: string;
}

/** BS_OPENROUTER_BASE_URL points OpenRouter at another OpenAI-compatible URL (tests use a local mock). */
export const OPENROUTER_BASE = process.env.BS_OPENROUTER_BASE_URL || 'https://openrouter.ai/api/v1';

export const PRESETS: Preset[] = [
  { id: 'openai', label: 'OpenAI', baseURL: 'https://api.openai.com/v1', keyEnv: ['OPENAI_API_KEY'] },
  { id: 'groq', label: 'Groq', baseURL: 'https://api.groq.com/openai/v1', keyEnv: ['GROQ_API_KEY'] },
  { id: 'together', label: 'Together AI', baseURL: 'https://api.together.xyz/v1', keyEnv: ['TOGETHER_API_KEY', 'TOGETHER_AI_API_KEY'] },
  { id: 'deepseek', label: 'DeepSeek (direct, optional)', baseURL: 'https://api.deepseek.com/v1', keyEnv: ['DEEPSEEK_API_KEY'], note: 'optional: DeepSeek models already run through OpenRouter (deepseek/*) with no extra key' },
  { id: 'ollama', label: 'Ollama (local)', baseURL: 'http://127.0.0.1:11434/v1', keyEnv: [], noKey: true, localPort: 11434 },
  { id: 'lmstudio', label: 'LM Studio (local)', baseURL: 'http://127.0.0.1:1234/v1', keyEnv: [], noKey: true, localPort: 1234 },
  { id: 'anthropic', label: 'Anthropic (via OpenRouter)', keyEnv: [], viaOpenRouter: 'anthropic/', note: 'Claude models run through your OpenRouter key (anthropic/* ids); no Anthropic key needed' },
];

export function preset(id: string | undefined): Preset | undefined {
  return id ? PRESETS.find((p) => p.id === id) : undefined;
}

/** Provider names become harness provider ids and env names: lowercase letters, digits, dashes. */
export function validProviderName(name: string): boolean {
  return /^[a-z][a-z0-9-]{0,31}$/.test(name) && name !== 'openrouter';
}

/** BS_<NAME>_API_KEY for a provider name (dashes become underscores). */
export function bsKeyEnv(name: string): string {
  return `BS_${name.toUpperCase().replace(/-/g, '_')}_API_KEY`;
}

/** Is a TCP port open on localhost? Used only by explicit detect/doctor runs. */
export function probePort(port: number, timeoutMs = 300): Promise<boolean> {
  return new Promise((resolve) => {
    const s = createConnection({ host: '127.0.0.1', port });
    const done = (ok: boolean) => { s.destroy(); resolve(ok); };
    s.setTimeout(timeoutMs, () => done(false));
    s.once('connect', () => done(true));
    s.once('error', () => done(false));
  });
}

export interface Detected { preset: Preset; reason: string }

/** Presets the user could add right now: a key in the environment, or a local server answering. */
export async function detectProviders(env: NodeJS.ProcessEnv = process.env, probeLocal = true): Promise<Detected[]> {
  const out: Detected[] = [];
  for (const p of PRESETS) {
    if (p.viaOpenRouter) continue;
    const envName = [bsKeyEnv(p.id), ...p.keyEnv].find((n) => env[n]?.trim());
    if (envName) { out.push({ preset: p, reason: `env ${envName}` }); continue; }
    if (probeLocal && p.localPort && await probePort(p.localPort)) out.push({ preset: p, reason: `listening on 127.0.0.1:${p.localPort}` });
  }
  return out;
}

/** GET <baseURL>/models on an OpenAI-compatible endpoint; ids only. The key goes to that host only. */
export interface EndpointModel { id: string; /** the endpoint says it takes a reasoning effort */ reasoning?: boolean; vision?: boolean }

/** GET <base>/models with whatever capability hints the endpoint gives (OpenRouter-style supported_parameters, capabilities, modalities). */
export async function listEndpointModelInfo(baseURL: string, key?: string, timeoutMs = 8000): Promise<EndpointModel[]> {
  const res = await fetch(baseURL.replace(/\/+$/, '') + '/models', {
    headers: key ? { authorization: `Bearer ${key}` } : {},
    signal: AbortSignal.timeout(timeoutMs),
  });
  if (!res.ok) throw new Error(`${new URL(baseURL).host}/models: HTTP ${res.status}`);
  const body = (await res.json()) as { data?: Record<string, unknown>[]; models?: Record<string, unknown>[] };
  const list = body.data ?? body.models ?? [];
  return list.map((m) => {
    const id = String(m.id ?? m.name ?? '');
    const params = Array.isArray(m.supported_parameters) ? (m.supported_parameters as string[]) : [];
    const caps = (m.capabilities ?? {}) as Record<string, unknown>;
    const capList = Array.isArray(m.capabilities) ? (m.capabilities as string[]) : [];
    const reasoning = params.some((x) => /^(reasoning|reasoning_effort|include_reasoning)$/.test(x)) || caps.reasoning === true || capList.includes('thinking') || capList.includes('reasoning') || m.reasoning === true;
    const mods = ((m.architecture as { input_modalities?: string[] } | undefined)?.input_modalities) ?? [];
    const vision = mods.includes('image') || caps.vision === true || capList.includes('vision');
    return { id, ...(reasoning ? { reasoning } : {}), ...(vision ? { vision } : {}) };
  }).filter((m) => m.id);
}

export async function listEndpointModels(baseURL: string, key?: string, timeoutMs = 8000): Promise<string[]> {
  return (await listEndpointModelInfo(baseURL, key, timeoutMs)).map((m) => m.id);
}

export interface KeyCheck { ok: boolean; status?: number; label?: string; freeTier?: boolean; error?: string }

/** Validate an OpenRouter key against GET /api/v1/key. Network errors are reported, not treated as invalid. */
export async function validateOpenRouterKey(key: string, timeoutMs = 8000): Promise<KeyCheck> {
  try {
    const res = await fetch(`${OPENROUTER_BASE}/key`, { headers: { authorization: `Bearer ${key}` }, signal: AbortSignal.timeout(timeoutMs) });
    if (res.status === 401 || res.status === 403) return { ok: false, status: res.status, error: 'OpenRouter rejected this key' };
    if (!res.ok) return { ok: false, status: res.status, error: `OpenRouter answered HTTP ${res.status}` };
    const body = (await res.json()) as { data?: { label?: string; is_free_tier?: boolean } };
    return { ok: true, status: res.status, label: body.data?.label, freeTier: body.data?.is_free_tier };
  } catch (err) {
    return { ok: false, error: `could not reach openrouter.ai (${(err as Error).message})` };
  }
}

/** Looks like an OpenRouter key? Used only to catch obvious paste mistakes. */
export function looksLikeOpenRouterKey(k: string): boolean {
  return /^sk-or-[A-Za-z0-9_-]{10,}$/.test(k.trim());
}
