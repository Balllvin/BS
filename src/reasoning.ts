/**
 * What a model really takes for reasoning, from OpenRouter's own model metadata (GET /api/v1/models:
 * the `reasoning` object and `supported_parameters`), or from what the user declared for a
 * bring-your-own endpoint. Nothing here is guessed from a model's name.
 *
 * OpenRouter's documented contract (docs/guides/best-practices/reasoning-tokens):
 *   - no `reasoning` object: the model has no reasoning control (routers such as openrouter/auto and
 *     openrouter/free omit it too: the routed model decides);
 *   - `supported_efforts` an array: exactly these `reasoning.effort` values, highest first;
 *     `null`: every gateway value; omitted: the model exposes no effort selection;
 *   - `mandatory`: reasoning cannot be turned off (never send effort "none");
 *   - `default_enabled` / `default_effort`: what the model does when the request names no effort.
 */

/** Every `reasoning.effort` value OpenRouter's gateway knows, highest first. */
export const GATEWAY_EFFORTS = ['max', 'xhigh', 'high', 'medium', 'low', 'minimal', 'none'] as const;
/** BS level names (the harness's), lowest first. `off` is OpenRouter's `none`. */
export const LEVELS = ['off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'] as const;

/** The `reasoning` object of one row of OpenRouter's /models, kept as OpenRouter sent it. */
export interface OpenRouterReasoning {
  mandatory?: boolean;
  default_enabled?: boolean;
  supported_efforts?: string[] | null;
  default_effort?: string;
  supports_max_tokens?: boolean;
}
/** What BS caches per model: the raw object (absent = OpenRouter lists none) and whether the reasoning parameter is accepted. */
export interface ReasoningFacts { reasoning?: OpenRouterReasoning | null; param: boolean }

export type ReasoningKind =
  /** OpenRouter lists no reasoning for the model. */
  | 'none'
  /** A router (openrouter/auto, openrouter/free, …): accepts the parameter, but the routed model decides; BS sends no effort. */
  | 'router'
  /** Reasons, cannot be turned off, no effort levels (e.g. recursive/flint-v1.0:free). */
  | 'always'
  /** Reasons, no effort levels exposed; on or off by the model's default. */
  | 'fixed'
  /** Has effort levels. */
  | 'levels'
  /** BS has no data for this model (not in the cached OpenRouter list, or a BYO model nobody declared). */
  | 'unknown';

export interface ReasoningSpec {
  kind: ReasoningKind;
  /** Where the facts come from. */
  source: 'openrouter' | 'openrouter-snapshot' | 'declared' | 'harness' | 'none';
  /** Levels the user may pick, BS names, lowest first (`off` only when the model can turn reasoning off by request). */
  levels: string[];
  /** For the harness patch: BS level → wire value (`reasoningEfforts`), or false = send no reasoning parameter at all. */
  wire: Record<string, string | null> | false;
  /** BS level sent when the user picks no effort ('' = nothing is sent; the model's own default applies). */
  defaultLevel: string;
  /** The model's own default, for labels (e.g. "high", "on", "off"). */
  modelDefault?: string;
  mandatory?: boolean;
  /** BYO: the user named the levels (false: the OpenAI-style reasoning_effort set a plain marking stands for). */
  levelsDeclared?: boolean;
}

/** BS level for an OpenRouter effort value. */
export function levelOf(effort: string): string { return effort === 'none' ? 'off' : effort; }
/** OpenRouter effort value for a BS level. */
export function effortOf(level: string): string { return level === 'off' ? 'none' : level; }

const NONE: ReasoningSpec = { kind: 'none', source: 'openrouter', levels: [], wire: false, defaultLevel: '' };

/** Facts from one /models row. */
export function factsOf(row: { reasoning?: OpenRouterReasoning | null; supported_parameters?: string[] }): ReasoningFacts {
  const params = row.supported_parameters ?? [];
  return { ...(row.reasoning ? { reasoning: row.reasoning } : {}), param: params.includes('reasoning') || params.includes('include_reasoning') || params.includes('reasoning_effort') };
}

/** Reasoning spec of an OpenRouter model from its facts. */
export function specFromOpenRouter(f: ReasoningFacts | undefined, source: 'openrouter' | 'openrouter-snapshot' = 'openrouter'): ReasoningSpec {
  if (!f) return { kind: 'unknown', source: 'none', levels: [], wire: false, defaultLevel: '' };
  const r = f.reasoning;
  if (!r) return f.param ? { ...NONE, kind: 'router', source } : { ...NONE, source };
  const mandatory = r.mandatory === true;
  const on = r.default_enabled !== false;
  if (r.supported_efforts === undefined) {
    // No effort selection: BS sends nothing and the model does what it does by default.
    return fixedSpec(r, source);
  }
  const efforts = (r.supported_efforts === null ? [...GATEWAY_EFFORTS] : r.supported_efforts).filter((e) => (GATEWAY_EFFORTS as readonly string[]).includes(e));
  const canOff = efforts.includes('none') && !mandatory;
  const levels = LEVELS.filter((l) => l === 'off' ? canOff : efforts.includes(l));
  const wire: Record<string, string | null> = {};
  for (const l of levels) wire[l] = effortOf(l);
  const modelDefault = !on || r.default_effort === 'none' ? 'off' : r.default_effort && efforts.includes(r.default_effort) ? levelOf(r.default_effort) : undefined;
  if (!levels.some((l) => l !== 'off')) return fixedSpec(r, source);
  // The harness sends `off`'s value ("none") whenever no level is picked. With `off` declared, "default"
  // is therefore sent as the model's own default level, named explicitly; without `off`, nothing is sent.
  const defaultLevel = canOff ? (modelDefault ?? 'off') : '';
  return { kind: 'levels', source, levels, wire, defaultLevel, ...(modelDefault ? { modelDefault } : {}), mandatory };
}

function fixedSpec(r: OpenRouterReasoning, source: ReasoningSpec['source']): ReasoningSpec {
  const mandatory = r.mandatory === true;
  const modelDefault = mandatory ? 'always on' : r.default_enabled === true ? 'on' : r.default_enabled === false ? 'off' : undefined;
  return { kind: mandatory ? 'always' : 'fixed', source, levels: [], wire: false, defaultLevel: '', ...(modelDefault ? { modelDefault } : {}), mandatory };
}

/** BYO: the user's declaration (`providers reasoning <name> <models> [--levels a,b]`). Not declared = unknown, nothing sent. */
export function specFromDeclared(declared: boolean, levels?: string[]): ReasoningSpec {
  if (!declared) return { kind: 'none', source: 'declared', levels: [], wire: false, defaultLevel: '' };
  // Declared without levels: the OpenAI-style reasoning_effort values the declaration names (config: "sent as OpenAI-style reasoning_effort").
  const ls = LEVELS.filter((l) => l !== 'off' && (levels?.length ? levels : BYO_DEFAULT_LEVELS).includes(l));
  const wire: Record<string, string | null> = {};
  for (const l of ls) wire[l] = l;
  return { kind: 'levels', source: 'declared', levels: ls, wire, defaultLevel: '', levelsDeclared: !!levels?.length };
}
/** Levels a BYO model marked as reasoning takes when the user named none: OpenAI-style reasoning_effort. */
export const BYO_DEFAULT_LEVELS = ['minimal', 'low', 'medium', 'high'];

/** Level BS selects for a requested effort ('' = the model's default): the level, '' to send nothing, or an error. */
export function resolveLevel(spec: ReasoningSpec, requested: string): { level: string } | { error: string } {
  if (!requested) return { level: spec.defaultLevel };
  if (spec.kind === 'unknown' && spec.source === 'harness') return { level: requested };
  if (spec.kind !== 'levels') return { error: `takes no reasoning effort (${describeSpec(spec)})` };
  if (!spec.levels.includes(requested)) return { error: `takes ${spec.levels.join(' | ')}${spec.mandatory ? ' (reasoning cannot be turned off)' : ''}` };
  return { level: requested };
}

/** One-line, human description of what the model takes. */
export function describeSpec(spec: ReasoningSpec): string {
  const from = spec.source === 'openrouter-snapshot' ? ' (OpenRouter, recorded 2026-10-24)' : '';
  switch (spec.kind) {
    case 'none': return spec.source === 'declared' ? 'not declared as a reasoning model, so no effort is sent (bscode providers reasoning <name> <model> to declare it)' : `no reasoning on OpenRouter${from}`;
    case 'router': return 'a router: the routed model decides; no effort sent';
    case 'always': return `always reasons; OpenRouter offers no effort levels for it${from}`;
    case 'fixed': return `${spec.modelDefault ? `reasoning ${spec.modelDefault} by default` : 'reasoning as the model defaults'}; OpenRouter offers no effort levels for it${from}`;
    case 'levels': return `effort ${spec.levels.join(' | ')}${spec.modelDefault ? ` (model default ${spec.modelDefault})` : ''}${spec.source === 'declared' ? (spec.levelsDeclared ? ' (as you declared)' : ' (you marked it as reasoning: OpenAI-style reasoning_effort; name its levels with --levels)') : from}`;
    case 'unknown': return spec.source === 'harness' ? 'levels from the harness provider profile' : 'reasoning unknown (not in OpenRouter\'s model list cache); no effort sent';
  }
}

/** Short picker label. */
export function shortLabel(spec: ReasoningSpec): string {
  switch (spec.kind) {
    case 'none': return '';
    case 'router': return 'router';
    case 'always': return 'reasons (no effort levels)';
    case 'fixed': return `reasoning${spec.modelDefault ? ` ${spec.modelDefault}` : ''} (no effort levels)`;
    case 'levels': return `effort ${spec.levels.join('|')}`;
    case 'unknown': return spec.source === 'harness' ? '' : 'reasoning ?';
  }
}
