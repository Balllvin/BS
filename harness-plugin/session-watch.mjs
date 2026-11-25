/**
 * Loaded by the DeepSeek Harness app. Watches one notice file, not the session
 * tree: walking that tree stalls the app. BS appends a session id to the notice
 * after it writes; this plugin announces that id.
 *
 * The entry sits in the user patch (~/.dsh/cordis.patch.yml), so every dsh start
 * loads it: the app, `dsh tui`, `dsh headless`. A throw from a timer here is an
 * uncaught error in that process and dsh exits 1 ("fatal load failure"), so:
 * - never read `ctx.settings`: the context proxy throws when the plugin did not
 *   inject it, or once the context is disposed (headless exits in under 1.5 s);
 * - every deferred call is guarded, skipped after dispose, and cleared on dispose.
 */
import { watch, readFileSync, existsSync, writeFileSync, appendFileSync } from 'node:fs';
import { join } from 'node:path';
import { homedir } from 'node:os';

export function idsIn(text, seen) {
  const out = [];
  for (const line of text.split('\n')) {
    const id = line.trim();
    if (!id || seen.has(id)) continue;
    seen.add(id);
    out.push(id);
  }
  return out;
}

/** Live OpenRouter rows the harness settings document accepts. A short payload is refused. */
export function openRouterEntries(body) {
  const out = [];
  const seen = new Set();
  for (const m of body?.data ?? []) {
    if (!m?.id || seen.has(m.id)) continue;
    const outputs = m.architecture?.output_modalities ?? ['text'];
    if (!outputs.includes('text')) continue;
    seen.add(m.id);
    const inputs = m.architecture?.input_modalities ?? ['text'];
    const entry = { id: m.id, input: inputs.includes('image') ? ['text', 'image'] : ['text'] };
    if (typeof m.name === 'string' && m.name) entry.name = m.name;
    if (Number.isInteger(m.context_length) && m.context_length > 0) entry.contextWindow = m.context_length;
    const cap = m.top_provider?.max_completion_tokens;
    if (Number.isInteger(cap) && cap > 0 && cap < 32768) entry.maxTokens = cap;
    out.push(entry);
  }
  return out.length >= 20 ? out : [];
}

/** The settings service, or undefined. Never throws: a missing or disposed service reads as absent. */
export function settingsOf(ctx) {
  try {
    const s = typeof ctx?.get === 'function' ? ctx.get('settings') : undefined;
    return typeof s?.update === 'function' ? s : undefined;
  } catch { return undefined; }
}

/** Run a sync or async job; nothing it throws or rejects escapes into the host process. */
export function guarded(job) {
  try {
    const p = job();
    if (p && typeof p.catch === 'function') p.catch(() => { /* swallowed: a background refresh */ });
  } catch { /* swallowed: a background refresh */ }
}

async function refreshOpenRouter(settingsFor) {
  if (!settingsFor()) return;
  let body;
  try {
    const res = await fetch('https://openrouter.ai/api/v1/models', { signal: AbortSignal.timeout(12000) });
    if (!res.ok) return;
    body = await res.json();
  } catch { return; }
  const models = openRouterEntries(body);
  const settings = settingsFor();
  if (!models.length || !settings) return;
  try {
    await settings.update('llm-pi-ai', { providers: { openrouter: { api: 'openai-completions', compat: { thinkingFormat: 'openrouter' }, models } } });
  } catch { /* a rejected write keeps the list already on disk */ }
}

/** Providers BS published for the harness app. OpenRouter's model list is left alone. */
export function sharedProviders(text) {
  let doc;
  try { doc = JSON.parse(text); } catch { return {}; }
  const out = {};
  for (const [name, row] of Object.entries(doc?.providers ?? {})) {
    if (!row || typeof row !== 'object') continue;
    if (row.native && !row.baseURL) {
      out[name] = Array.isArray(row.models) && row.models.length ? { models: row.models.filter((id) => typeof id === 'string').map((id) => ({ id })) } : {};
      continue;
    }
    if (typeof row.baseURL !== 'string' || !row.baseURL) continue;
    out[name] = {
      baseURL: row.baseURL,
      api: typeof row.api === 'string' ? row.api : 'openai-completions',
      ...(typeof row.apiKeyEnv === 'string' ? { apiKeyEnv: row.apiKeyEnv } : {}),
      ...(Array.isArray(row.models) && row.models.length ? { models: row.models.filter((id) => typeof id === 'string').map((id) => ({ id })) } : {}),
    };
  }
  return out;
}

async function applySharedProviders(settingsFor) {
  const settings = settingsFor();
  if (!settings) return;
  const file = join(homedir(), '.dsh', 'bs-providers.json');
  if (!existsSync(file)) return;
  let providers;
  try { providers = sharedProviders(readFileSync(file, 'utf8')); } catch { return; }
  if (!Object.keys(providers).length) return;
  try { await settings.update('llm-pi-ai', { providers }); } catch { /* keep the list already on disk */ }
}

/** Selected model in a harness profile patch. Pure. */
export function selectionOf(text) {
  const i = text.indexOf('id: agent-default-model');
  if (i < 0) return undefined;
  const slice = text.slice(i, i + 600);
  const provider = /(?:^|\n)\s+provider:\s*(\S+)/.exec(slice)?.[1];
  const model = /(?:^|\n)\s+model:\s*(\S+)/.exec(slice)?.[1];
  if (!provider || !model) return undefined;
  const bare = (s) => s.replace(/^["']|["']$/g, '');
  return { provider: bare(provider), model: bare(model) };
}

async function trackModel(settingsFor) {
  const settings = settingsFor();
  const file = join(homedir(), '.dsh', 'bs-model.json');
  const profile = join(homedir(), '.dsh', 'profiles', 'desktop', 'cordis.patch.yml');
  let published;
  try { published = JSON.parse(readFileSync(file, 'utf8')); } catch { published = undefined; }
  let fromProfile;
  try { fromProfile = selectionOf(readFileSync(profile, 'utf8')); } catch { fromProfile = undefined; }
  if (published?.provider && published?.model && fromProfile && (published.provider !== fromProfile.provider || published.model !== fromProfile.model) && published.at) {
    try { await settings?.update?.('agent-default-model', { provider: published.provider, model: published.model }); } catch { /* profile stays */ }
    return;
  }
  if (fromProfile && (!published || published.provider !== fromProfile.provider || published.model !== fromProfile.model)) {
    try { writeFileSync(file, JSON.stringify({ ...fromProfile, at: Date.now() }) + '\n', { mode: 0o600 }); } catch { /* next poll */ }
  }
}

/** One live token from the assistant stream, or undefined. OpenRouter already streams; this is that delta. */
export function streamLine(frame) {
  const chunk = frame?.chunk ?? frame;
  const k = chunk?.type === 'text-delta' ? 'assistant' : chunk?.type === 'reasoning-delta' ? 'thought' : '';
  if (!k || typeof chunk.text !== 'string' || !chunk.text) return '';
  return JSON.stringify({ k, t: chunk.text }) + '\n';
}

export const name = 'bs-session-watch';

export function apply(ctx, config = {}) {
  const file = config.notice || join(homedir(), '.dsh', 'bs-sync-notice');
  const seen = new Set();
  let live = true;
  const timers = new Set();
  /** Deferred work: skipped once disposed, guarded, cleared on dispose, never keeps dsh alive. */
  const later = (job, ms) => {
    const t = setTimeout(() => { timers.delete(t); if (live) guarded(job); }, ms);
    t.unref?.();
    timers.add(t);
  };
  const every = (job, ms) => {
    const t = setInterval(() => { if (live) guarded(job); }, ms);
    t.unref?.();
    timers.add(t);
  };
  const settingsFor = () => (live ? settingsOf(ctx) : undefined);
  let pending;
  const announce = () => {
    let text = '';
    try { text = readFileSync(file, 'utf8'); } catch { return; }
    for (const id of idsIn(text, seen)) {
      try {
        ctx.emit?.('api-session/added', {
          sessionId: id,
          updatedAt: Date.now(),
          agentAvailable: false,
          formatStatus: 'current',
          running: false,
          blank: false,
        });
      } catch { /* a bad emit must not kill the watch */ }
    }
  };
  const schedule = () => {
    if (!live || pending) return;
    pending = true;
    later(() => { pending = false; announce(); }, 200);
  };
  let watcher;
  try { watcher = watch(file, schedule); } catch { /* poll until the file exists */ }
  watcher?.on?.('error', () => { /* poll covers it */ });
  every(schedule, 2000);
  guarded(announce);
  // Refresh the catalogue after the app is up. A failed fetch leaves the saved list.
  later(() => Promise.all([refreshOpenRouter(settingsFor), applySharedProviders(settingsFor), trackModel(settingsFor)]), 1500);
  every(() => trackModel(settingsFor), 2000);
  const streamFile = process.env.BS_STREAM_FILE;
  let unlisten = () => {};
  if (streamFile && typeof ctx.on === 'function') {
    try {
      const off = ctx.on('agent/assistant-stream', (payload) => {
        const line = streamLine(payload?.frame);
        if (!line) return;
        try { appendFileSync(streamFile, line); } catch { /* the next delta still tries */ }
      });
      if (typeof off === 'function') unlisten = off;
    } catch { /* this profile has no stream bus; the committed reply still arrives */ }
  }
  const stop = () => {
    live = false;
    try { unlisten(); } catch { /* already gone */ }
    for (const t of timers) clearTimeout(t);
    timers.clear();
    try { watcher?.close?.(); } catch { /* already closed */ }
  };
  try {
    if (typeof ctx.effect === 'function') ctx.effect(() => stop, 'bs-session-watch');
    else ctx.on?.('dispose', stop);
  } catch { stop(); }
}
