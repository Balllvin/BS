/**
 * Preloaded into the harness process (`node --import`). Registers the loader (see policy-loader.ts)
 * and installs the globals it calls, from BS_SUBAGENTS (JSON written by BS from the user's and the
 * project's subagent setup; see subagents.ts).
 */
import * as mod from 'node:module';
import { mkdirSync } from 'node:fs';
import { mark } from './perf.js';
import { loadSync } from './policy-loader.js';

mark('child.hook');

// The rewrite hooks run in this thread when Node has registerHooks (22.15+); the async
// register() fallback sends every module load through a loader thread.
const m = mod as typeof mod & { registerHooks?: (h: { load: typeof loadSync }) => unknown };
if (typeof m.registerHooks === 'function') m.registerHooks({ load: loadSync });
else mod.register('./policy-loader.js', import.meta.url);

// V8 code cache for the harness's ~1k modules, in BS's own folder (mode 0700), never the shared
// temp dir. BS_COMPILE_CACHE names the folder (set by BS); BS_NO_COMPILE_CACHE=1 turns it off.
const cacheDir = process.env.BS_COMPILE_CACHE;
if (cacheDir && !process.env.BS_NO_COMPILE_CACHE && typeof mod.enableCompileCache === 'function') {
  try { mkdirSync(cacheDir, { recursive: true, mode: 0o700 }); mod.enableCompileCache(cacheDir); } catch { /* a cold start is fine */ }
  // Write new cache entries once startup is over, not at exit: a first run otherwise spends ~100 ms
  // writing the whole cache while it shuts down. (Later loads are still written at exit.)
  setTimeout(() => { try { mod.flushCompileCache?.(); } catch { /* best effort */ } }, 1500).unref();
}

interface Route { provider?: string; model?: string; reasoningEffort?: string }
/** levels: what the child model lists (undefined = the harness decides); defaultEffort: sent when it gets none ('' = nothing). */
interface Facts { levels?: string[]; defaultEffort?: string }
interface Payload {
  inheritEffort: boolean;
  tools: Record<string, { note: string; route: Route; label: string; noEffort?: boolean } & Facts>;
  fixed?: Route;
  fixedFacts?: Facts;
  allowed: ({ provider: string; model: string } & Facts)[];
}
const g = globalThis as Record<string, unknown>;
let payload: Payload | undefined;
try { payload = process.env.BS_SUBAGENTS ? JSON.parse(process.env.BS_SUBAGENTS) as Payload : undefined; } catch { payload = undefined; }

if (payload) {
  const p = payload;
  const log = (s: string) => process.stderr.write(`[bs] ${s}\n`);
  g.__bsSubagentNote = (name: string) => p.tools[name]?.note ?? '';
  g.__bsChildOptions = (name: string, parent: Route | undefined, opts: Route | undefined) => {
    let out = opts;
    const t = p.tools[name];
    const noEffort = !!t?.noEffort;
    // A fixed route on its own resets effort to the child model's default; "inherit" means the parent's,
    // and only when the child model lists that level (else its own default, named, so nothing is guessed).
    if (out && (out.provider || out.model) && out.reasoningEffort === undefined && !noEffort) {
      const pe = parent?.reasoningEffort;
      const fits = (e: string) => !t?.levels || t.levels.includes(e);
      if (p.inheritEffort && pe !== undefined && fits(pe)) out = { ...out, reasoningEffort: pe };
      else if (t?.defaultEffort) out = { ...out, reasoningEffort: t.defaultEffort };
    }
    const shown = { provider: out?.provider ?? parent?.provider, model: out?.model ?? parent?.model, effort: noEffort ? 'none (model takes none)' : out?.reasoningEffort ?? parent?.reasoningEffort };
    log(`subagent tool ${name}: ${shown.provider}/${shown.model} effort ${shown.effort ?? 'default'}${out ? '' : ' (same as parent)'}`);
    return out;
  };
  g.__bsWorkflowChild = (req: { provider?: string; model?: string }) => {
    const named = req.provider !== undefined || req.model !== undefined;
    if (named) {
      const ok = p.allowed.some((a) => (req.provider === undefined || a.provider === req.provider) && (req.model === undefined || a.model === req.model));
      if (!ok) throw new Error(`workflow child route ${req.provider ?? '(parent provider)'}/${req.model ?? '(parent model)'} is not in the user's subagent setup; omit provider/model${p.allowed.length ? ` or use one of: ${p.allowed.map((a) => `${a.provider}/${a.model}`).join(', ')}` : ''}`);
      const hit = p.allowed.find((a) => (req.provider === undefined || a.provider === req.provider) && (req.model === undefined || a.model === req.model))!;
      const want = p.fixed?.reasoningEffort;
      const eff = want && (!hit.levels || hit.levels.includes(want)) ? want : hit.defaultEffort || undefined;
      log(`workflow child: ${hit.provider}/${hit.model}${eff ? ` effort ${eff}` : ''}`);
      return { agentOptions: { provider: hit.provider, model: hit.model, ...(eff ? { reasoningEffort: eff } : {}) } };
    }
    if (p.fixed) {
      const f = p.fixed.model && p.fixed.reasoningEffort === undefined && p.fixedFacts?.defaultEffort && !p.inheritEffort ? { ...p.fixed, reasoningEffort: p.fixedFacts.defaultEffort } : p.fixed;
      log(`workflow child: ${f.provider ?? 'parent'}/${f.model ?? 'parent'} effort ${f.reasoningEffort ?? (p.inheritEffort ? 'as parent' : 'default')}`);
      return { agentOptions: { ...f } };
    }
    return {};
  };
}
