/**
 * Permission modes, named like the reference CLI's (`--permission-mode` and the
 * settings key `permission_mode`). Each maps onto a DeepSeek Harness sandbox preset
 * (read-only / workspace-write / danger-full-access, selected via DSH_PERMISSION_MODE)
 * plus a BS-side policy for answering the harness's permission requests.
 *
 *   plan            read-only sandbox, approvals declined (plan first)
 *   ask  (default)  workspace-write sandbox, asks before file edits, shell commands and anything riskier
 *   auto            workspace-write sandbox, auto-approves (rule-based guard still asks
 *                   for sandbox escalation)
 *   dont-ask        workspace-write sandbox, declines every approval prompt without asking
 *   always-approve  no sandbox, no approvals (danger-full-access): YOLO, unsandboxed
 */
export interface ModeDef {
  id: string;
  label: string;
  /** DeepSeek Harness permission preset. */
  harnessPreset: SandboxPreset;
  /** How BS answers session/request_permission. */
  permission: 'ask' | 'allow' | 'reject';
  /** Extra system-prompt guidance appended for this mode. */
  guidance?: string;
  color: 'plan' | 'ask' | 'agent' | 'yolo';
  blurb: string;
  /** Reference CLI `--permission-mode` value. */
  ref: string;
  /** Shown in Shift+Tab cycling. */
  cycle: boolean;
}
export type SandboxPreset = 'read-only' | 'workspace-write' | 'danger-full-access';

export const PLAN_GUIDANCE = [
  'You are in BS plan mode. Explore and design before anything is executed.',
  'Use only non-mutating reads, searches, and checks to ground the plan in the actual repository.',
  'Do not edit or write files, change configuration, install packages, or commit. Writes are blocked by a read-only sandbox.',
  'Finish with a decision-complete plan in markdown that starts with a # title: goal and success criteria,',
  'changes grouped by file or subsystem, edge cases, tests, and explicit assumptions.',
  'The user switches BS to ask or auto mode to carry the plan out.',
].join(' ');

export const MODES: ModeDef[] = [
  { id: 'plan', label: 'PLAN', harnessPreset: 'read-only', permission: 'reject', guidance: PLAN_GUIDANCE, color: 'plan', ref: 'plan', cycle: true,
    blurb: 'read-only sandbox, plans before acting' },
  { id: 'ask', label: 'ASK', harnessPreset: 'workspace-write', permission: 'ask', color: 'ask', ref: 'default', cycle: true,
    blurb: 'asks before file edits and shell commands' },
  { id: 'auto', label: 'AUTO', harnessPreset: 'workspace-write', permission: 'allow', color: 'agent', ref: 'auto', cycle: true,
    blurb: 'edits in the workspace, auto-approves (network and sandbox escalation still ask)' },
  { id: 'always-approve', label: 'ALWAYS-APPROVE', harnessPreset: 'danger-full-access', permission: 'allow', color: 'yolo', ref: 'bypassPermissions', cycle: true,
    blurb: 'no sandbox, no approvals (danger-full-access, unsandboxed)' },
  { id: 'dont-ask', label: 'DONT-ASK', harnessPreset: 'workspace-write', permission: 'reject', color: 'ask', ref: 'dontAsk', cycle: false,
    blurb: 'edits in the workspace, declines every approval prompt' },
];

/** Every accepted spelling: reference CLI names, older BS names, case-insensitive. */
export const MODE_ALIASES: Record<string, string> = {
  plan: 'plan', 'read-only': 'plan', readonly: 'plan',
  ask: 'ask', default: 'ask', normal: 'ask',
  auto: 'auto', agent: 'auto', acceptedits: 'auto', 'accept-edits': 'auto',
  'always-approve': 'always-approve', alwaysapprove: 'always-approve', yolo: 'always-approve', bypasspermissions: 'always-approve', 'bypass-permissions': 'always-approve', 'danger-full-access': 'always-approve', 'full-access': 'always-approve',
  'dont-ask': 'dont-ask', dontask: 'dont-ask',
};

export function resolveModeId(id: string | undefined): string | undefined {
  if (!id) return undefined;
  return MODE_ALIASES[id.trim().toLowerCase()];
}

export function getMode(id: string): ModeDef {
  const r = resolveModeId(id);
  return MODES.find((m) => m.id === r) ?? MODES[1];
}

/** Shift+Tab: ask → plan → auto → always-approve → ask, as in the reference CLI (dont-ask, off the ring, goes to plan). */
export const CYCLE = ['ask', 'plan', 'auto', 'always-approve'];
export function nextMode(id: string): ModeDef {
  const cur = getMode(id).id;
  const i = CYCLE.indexOf(cur);
  return getMode(i < 0 ? 'plan' : CYCLE[(i + 1) % CYCLE.length]);
}

/** Sandbox profiles (`--sandbox`, settings key `sandbox`), reference names first, harness names as aliases. */
export const SANDBOX_PROFILES: Record<string, { preset: SandboxPreset; strict: boolean; label: string }> = {
  workspace: { preset: 'workspace-write', strict: false, label: 'workspace (workspace-write)' },
  'read-only': { preset: 'read-only', strict: false, label: 'read-only' },
  strict: { preset: 'read-only', strict: true, label: 'strict (read-only, never any network)' },
  off: { preset: 'danger-full-access', strict: false, label: 'off (danger-full-access)' },
};
const SANDBOX_ALIASES: Record<string, string> = {
  workspace: 'workspace', 'workspace-write': 'workspace',
  'read-only': 'read-only', readonly: 'read-only',
  strict: 'strict',
  off: 'off', none: 'off', 'danger-full-access': 'off', 'full-access': 'off',
};
export function resolveSandbox(name: string | undefined): string | undefined {
  if (!name) return undefined;
  return SANDBOX_ALIASES[name.trim().toLowerCase()];
}
/** The harness preset a session runs with: an explicit sandbox profile wins over the mode's default. */
export function presetFor(mode: ModeDef, sandbox?: string): SandboxPreset {
  // plan is always read-only and always-approve is always unsandboxed; the profile tunes the rest.
  if (mode.id === 'plan' || mode.id === 'always-approve') return mode.harnessPreset;
  const s = resolveSandbox(sandbox);
  return s ? SANDBOX_PROFILES[s].preset : mode.harnessPreset;
}
/** `--sandbox strict`: read-only and never any network, not even when approved. */
export function isStrict(sandbox?: string): boolean {
  const s = resolveSandbox(sandbox);
  return !!s && SANDBOX_PROFILES[s].strict;
}

/**
 * Every reasoning-effort name BS knows ('' = the model's default). These are OpenRouter's gateway values
 * (`none` is called `off` here); each model takes only the subset its provider lists (see reasoning.ts).
 */
export const EFFORTS = ['', 'off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'];
/** Effort names as typed: `default` is '', OpenRouter's `none` is `off`. Nothing else is renamed. */
export function resolveEffort(e: string): string {
  const v = e.trim().toLowerCase();
  if (v === 'default') return '';
  if (v === 'none') return 'off';
  return v;
}
export function effortLabel(e: string): string { return e === '' ? 'default' : e; }
