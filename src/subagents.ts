/**
 * Subagent model and reasoning-effort setups (per user in ~/.bs/config.json, per project in
 * <project>/.bs/config.json):
 *   inherit  children use the parent's exact request config (provider, model with variant, effort)
 *   fixed    children use one configured target / effort
 *   options  one delegation tool per option (subagent_<name>), each carrying the user's note on
 *            when to use it; the parent picks by matching the task to the notes
 * The harness's own delegation tool takes `agentOptions` per tool instance; BS sets them in the
 * patch and the policy hook adds the notes to each tool's description and enforces the same
 * rules on workflow children.
 */
import type { BsConfig } from './config.js';
import { parseTarget, wireModel, formatTarget, reasoningFor, type FallbackTarget } from './models.js';

export interface ChildRoute { provider?: string; model?: string; reasoningEffort?: string }
export interface SubagentTool {
  /** Tool name the model calls: `subagent` or `subagent_<option>`. */
  toolName: string;
  /** Option names this tool stands for ('' = the plain tool). */
  modelOption: string;
  effortOption: string;
  /** Fixed child route ({} = everything from the parent). */
  route: ChildRoute;
  /** User notes shown to the parent in the tool description. */
  note: string;
  /** Human label: "openrouter:x/y · effort low" or "same as parent". */
  label: string;
  /** The child model is known to take no reasoning effort: never pass the parent's. */
  noEffort?: boolean;
  /** Levels the child model lists (OpenRouter metadata or your declaration); undefined = the harness profile decides. */
  levels?: string[];
  /** Level sent when the child gets no effort ('' = none sent). */
  defaultEffort?: string;
}
export interface SubagentPlan {
  tools: SubagentTool[];
  /** True when every child is pinned to the parent (model and effort inherit). */
  pinned: boolean;
  /** Effort inherits from the parent even when the route is fixed. */
  inheritEffort: boolean;
  /** Routes a workflow script may name explicitly (the parent's own route is always allowed). */
  allowed: (FallbackTarget & { levels?: string[]; defaultEffort?: string })[];
  /** Combinations left out because the model takes no reasoning effort (shown as a notice). */
  skipped: string[];
}

const MAX_TOOLS = 16;

function targetRoute(s: string, cfg: BsConfig): { route: ChildRoute; t: FallbackTarget } {
  const t = parseTarget(s, cfg);
  return { t, route: { provider: t.provider, model: wireModel(t.provider, t.model, cfg.modelVariant) } };
}

/** Delegation tools for a config. Throws on a setup that cannot work (no options, too many tools). */
export function subagentPlan(cfg: BsConfig): SubagentPlan {
  const sm = cfg.subagentModel ?? { mode: 'inherit' };
  const se = cfg.subagentEffort ?? { mode: 'inherit' };
  type M = { name: string; route: ChildRoute; note: string; label: string; noEffort?: boolean; levels?: string[]; defaultEffort?: string };
  const models: M[] = [];
  // Per child model, the levels it really lists (reasoning.ts); a harness-profile provider is left to the harness.
  const facts = (provider: string, model: string): { levels?: string[]; defaultEffort?: string; noEffort?: boolean } => {
    const s = reasoningFor(provider, model, cfg);
    if (s.kind === 'unknown' && s.source === 'harness') return {};
    return { levels: s.levels, defaultEffort: s.defaultLevel, ...(s.levels.length ? {} : { noEffort: true }) };
  };
  const parentFacts = facts(cfg.provider, cfg.model);
  const allowed: SubagentPlan['allowed'] = [];
  if (sm.mode === 'fixed' && sm.model) {
    const { route, t } = targetRoute(sm.model, cfg);
    const f = facts(t.provider, t.model);
    models.push({ name: '', route, note: '', label: formatTarget({ provider: t.provider, model: route.model! }, ''), ...f });
    allowed.push({ provider: t.provider, model: route.model!, ...(f.levels ? { levels: f.levels, defaultEffort: f.defaultEffort } : {}) });
  } else if (sm.mode === 'options') {
    if (!sm.options?.length) throw new Error('subagent_model is "options" but no options are set (subagent_model_options)');
    models.push({ name: '', route: {}, note: '', label: 'same model as you', ...parentFacts });
    for (const o of sm.options) {
      const { route, t } = targetRoute(o.model, cfg);
      const f = facts(t.provider, t.model);
      models.push({ name: o.name, route, note: o.note, label: formatTarget({ provider: t.provider, model: route.model! }, ''), ...f });
      allowed.push({ provider: t.provider, model: route.model!, ...(f.levels ? { levels: f.levels, defaultEffort: f.defaultEffort } : {}) });
    }
  } else models.push({ name: '', route: {}, note: '', label: 'same model as you', ...parentFacts });
  const why = (m: M) => m.levels?.length ? `${m.label} takes ${m.levels.join(' | ')}` : `${m.label} takes no reasoning effort`;
  const extra = (m: M) => ({ ...(m.noEffort ? { noEffort: true } : {}), ...(m.levels ? { levels: m.levels, defaultEffort: m.defaultEffort ?? '' } : {}) });

  type E = { name: string; effort?: string; note: string; label: string };
  const efforts: E[] = [];
  if (se.mode === 'fixed' && se.effort) efforts.push({ name: '', effort: se.effort, note: '', label: `effort ${se.effort}` });
  else if (se.mode === 'options') {
    if (!se.options?.length) throw new Error('subagent_effort is "options" but no options are set (subagent_effort_options)');
    efforts.push({ name: '', note: '', label: 'your effort' });
    for (const o of se.options) efforts.push({ name: o.name, effort: o.effort, note: o.note, label: `effort ${o.effort}` });
  } else efforts.push({ name: '', note: '', label: 'your effort' });

  const tools: SubagentTool[] = [];
  const skipped: string[] = [];
  for (const m of models) for (const e of efforts) {
    if (e.effort && m.levels && !m.levels.includes(e.effort)) {
      // A level the model does not list: a fixed effort is dropped on the single tool (the model's default applies); an effort option is left out.
      if (e.name) { skipped.push(`${['subagent', m.name, e.name].filter(Boolean).join('_')} (${why(m)})`); continue; }
      if (!m.name && (sm.mode === 'options' || se.mode === 'options')) { skipped.push(`effort ${e.effort} for ${m.label} (${m.levels.length ? `it takes ${m.levels.join(' | ')}` : 'it takes no reasoning effort'})`); continue; }
      const dflt = m.levels.length ? `its default effort${m.defaultEffort ? ` ${m.defaultEffort}` : ''}` : 'no effort (model takes none)';
      tools.push({ toolName: m.name ? `subagent_${m.name}` : 'subagent', modelOption: m.name, effortOption: '', route: { ...m.route }, note: m.note ? `model ${m.label}: ${m.note}` : '', label: `${m.label} · ${dflt}`, ...extra(m) });
      skipped.push(`effort ${e.effort} for ${m.label} (${m.levels.length ? `it takes ${m.levels.join(' | ')}` : 'it takes no reasoning effort'})`);
      continue;
    }
    const parts = [m.name, e.name].filter(Boolean);
    // Options mode offers only option tools: no generic `subagent` (your model, your effort) beside them.
    if (!parts.length && (sm.mode === 'options' || se.mode === 'options')) continue;
    const route: ChildRoute = { ...m.route, ...(e.effort ? { reasoningEffort: e.effort } : {}) };
    const note = [m.note && `model ${m.label}: ${m.note}`, e.note && `${e.label}: ${e.note}`].filter(Boolean).join('; ');
    tools.push({ toolName: parts.length ? `subagent_${parts.join('_')}` : 'subagent', modelOption: m.name, effortOption: e.name, route, note, label: `${m.label} · ${e.effort || !m.noEffort ? e.label : 'no effort (model takes none)'}`, ...extra(m) });
  }
  if (!tools.length) throw new Error(`no subagent tool left: ${skipped.join('; ') || 'empty setup'}`);
  if (tools.length > MAX_TOOLS) throw new Error(`${tools.length} subagent tools (model options × effort options); keep it at ${MAX_TOOLS} or fewer`);
  return { tools, pinned: sm.mode === 'inherit' && se.mode === 'inherit', inheritEffort: se.mode === 'inherit', allowed, skipped };
}

/** The description suffix the parent sees on one delegation tool. */
export function toolNote(t: SubagentTool, plan: SubagentPlan): string {
  const base = ` [BS subagent setup] This tool runs the child on: ${t.label}.`;
  if (plan.tools.length === 1) return base + ' This is the user\'s BS setting; do not try to pick another model.';
  const others = plan.tools.filter((x) => x !== t && x.note).map((x) => `${x.toolName} (${x.note})`).join('; ');
  return base + (t.note ? ` Use it when: ${t.note}.` : ' Use it when no other subagent_* option fits the task.') +
    (others ? ` Other options: ${others}. Pick the tool whose note matches the task.` : '');
}

function plainRoute(plan: SubagentPlan): ChildRoute | undefined {
  // Options mode has no plain tool: use the model of a tool that is not a model option (effort left to the parent).
  const plain = plan.tools.find((t) => t.toolName === 'subagent')?.route;
  const noModelOpt = plan.tools.find((t) => !t.modelOption)?.route;
  const r: ChildRoute | undefined = plain ?? (noModelOpt ? { ...noModelOpt, reasoningEffort: undefined } : undefined);
  return r && (r.model || r.reasoningEffort) ? r : undefined;
}

function plainFacts(plan: SubagentPlan): { levels?: string[]; defaultEffort?: string } | undefined {
  const t = plan.tools.find((x) => x.toolName === 'subagent') ?? plan.tools.find((x) => !x.modelOption);
  return t?.levels ? { levels: t.levels, defaultEffort: t.defaultEffort ?? '' } : undefined;
}

/** What the policy hook needs inside the harness process (passed as BS_SUBAGENTS JSON). */
export function hookPayload(plan: SubagentPlan): string {
  return JSON.stringify({
    inheritEffort: plan.inheritEffort,
    tools: Object.fromEntries(plan.tools.map((t) => [t.toolName, { note: toolNote(t, plan), route: t.route, label: t.label, ...(t.noEffort ? { noEffort: true } : {}), ...(t.levels ? { levels: t.levels, defaultEffort: t.defaultEffort ?? '' } : {}) }])),
    // Workflow children that name no route get the plain \`subagent\` tool's route (the user's default child).
    fixed: plainRoute(plan),
    fixedFacts: plainFacts(plan),
    allowed: plan.allowed,
  });
}

/** One line per tool, for `bscode config`, /subagents and `inspect`. */
export function describePlan(plan: SubagentPlan): string[] {
  return [...plan.tools.map((t) => `${t.toolName.padEnd(24)} ${t.label}${t.note ? `  — ${t.note}` : ''}`), ...plan.skipped.map((x) => `(left out: ${x})`)];
}
