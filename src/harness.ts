/**
 * Backend bridge: runs the DeepSeek Harness (`dsh --profile acp`) as a child process
 * and talks to it over the Agent Client Protocol (ACP v1, JSON-RPC over stdio).
 *
 * BS owns: the patch overlay (providers, models, identity, skills, telemetry off),
 * the permission policy per mode, and the free-model fallback on 429/402/5xx.
 * The harness owns: the agent loop, tools (bash, fs, search, web, skills, subagents,
 * todos), sandboxing, compaction, and the session log. That log lives in the
 * shared store (~/.dsh/sessions) so the harness app sees the same chats.
 *
 * Boundary: BS is a pure harness client. It names any OpenAI-compatible provider
 * through {name, baseURL, api, models, headers?} and never contains engine- or
 * model-specific code. Local engines register themselves as ordinary providers.
 * PTC delegation and agent teamwork are stock DSH features, enabled by the stock
 * example overlays (apps/cli/config/examples/ptc.yml and team-mode.yml).
 */
import { spillRoot, sweepSpillRoot, runTmp, clearRunTmp, sweepRunTmp } from './tmparea.js';
import { spawn, type ChildProcess } from 'node:child_process';
import { EventEmitter } from 'node:events';
import { createRequire } from 'node:module';
import { dirname, join } from 'node:path';
import { homedir } from 'node:os';
import { Readable, Writable } from 'node:stream';
import { createWriteStream, existsSync, readFileSync, writeFileSync, chmodSync, renameSync, type WriteStream } from 'node:fs';
import { Transform } from 'node:stream';
import { pathToFileURL, fileURLToPath } from 'node:url';
import type { Duplex } from 'node:stream';
import yaml from 'js-yaml';
import type * as acp from '@agentclientprotocol/sdk';

// The ACP client library loads while the harness boots (it is only needed once the bridge says hello),
// so its ~60 ms of module load is off the path to the first request.
let acpSdk: Promise<typeof import('@agentclientprotocol/sdk')> | undefined;
const loadAcp = () => (acpSdk ??= import('@agentclientprotocol/sdk'));
import { PACKAGE_ROOT, NAME, COMMAND } from './brand.js';
import { paths, ensureHome, allKeys, redact, providerNeedsKey, DEFAULT_CONFIG, harnessDir, loadConfig, type BsConfig, type ProviderId } from './config.js';
import { subagentPlan, hookPayload, type SubagentTool } from './subagents.js';
import { OPENROUTER_BASE } from './providers.js';
import type { ImageAttachment } from './images.js';
import { getMode, presetFor, isStrict, resolveEffort, type ModeDef } from './modes.js';
import { resolveLevel, describeSpec, type ReasoningSpec } from './reasoning.js';
import { reasoningFor, ensureReasoningData, modelsFor, isRateLimitOrUnavailable, dailyFreeLimit, dailyLimitMessage, readableError, clip, type DailyLimit, fallbackChain, isVisionModel, imageSupport, wireModel, visionCandidates, visionTarget, formatTarget, type FallbackTarget, type ModelInfo } from './models.js';
import { skillRoots } from './skills.js';
import { mark } from './perf.js';
import { adoptPrivateSessions, installDesktopWatch, noteSession, sharedSessionsRoot } from './sync.js';
import { sweepKvCache } from './kvcache.js';

const require = createRequire(import.meta.url);

export function dshBin(): string {
  const pkg = require.resolve('@deepseek-ai/dsh/package.json');
  return join(dirname(pkg), 'lib', 'bin.js');
}

/** The image check used a regex. On a multi-megabyte screenshot that overflows the stack and the prompt is never queued. */
function patchAcpImageCheck(): void {
  let file: string;
  try { file = join(dirname(require.resolve('@deepseek-ai/dsh/package.json')), '..', 'dsh-acp', 'lib', 'index.js'); }
  catch { return; }
  let text: string;
  try { text = readFileSync(file, 'utf8'); } catch { return; }
  if (!text.includes('CANONICAL_BASE64.test')) return;
  const next = text
    .replace('const CANONICAL_BASE64 = /^(?:[A-Za-z0-9+/]{4})*(?:[A-Za-z0-9+/]{2}==|[A-Za-z0-9+/]{3}=)?$/;',
      `function isCanonicalBase64(value) { const n = value.length; if (n === 0 || n % 4 !== 0) return false; for (let i = 0; i < n; i++) { const c = value.charCodeAt(i); if (c === 61) { for (let j = i; j < n; j++) if (value.charCodeAt(j) !== 61) return false; return i >= n - 2; } if (!((c >= 65 && c <= 90) || (c >= 97 && c <= 122) || (c >= 48 && c <= 57) || c === 43 || c === 47)) return false; } return true; }`)
    .replace('if (!CANONICAL_BASE64.test(block.data))', 'if (!isCanonicalBase64(block.data))');
  if (next !== text) { try { writeFileSync(file, next); } catch { /* the installed copy may already be patched */ } }
}

/** Provider id as the harness sees it (BS names are already valid harness ids). */
export function harnessProvider(p: ProviderId): string {
  return p;
}

/** Env/credential ref the harness resolves for a provider's key. Never a vendor's own variable name. */
export function harnessKeyRef(p: ProviderId): string {
  return `BS_KEY_${p.toUpperCase().replace(/-/g, '_')}`;
}

/** The harness plugin BS ships (see harness-plugin/bs-bridge.mjs). */
export function bridgePluginPath(): string {
  return join(PACKAGE_ROOT, 'harness-plugin', 'bs-bridge.mjs');
}

/** BS_NO_BRIDGE=1 runs without the plugin (mode changes then restart the backend; keys go by env). */
export function bridgeEnabled(): boolean {
  return !process.env.BS_NO_BRIDGE && existsSync(bridgePluginPath());
}

/**
 * Harness plugins BS turns off. None of them is needed for a BYOK session and each one either
 * talks to a vendor service or can reach arbitrary hosts:
 * telemetry/feedback export, the vendor account login and its LLM routes, vendor-specific API
 * extensions and session-log upload, plugin inventory reporting, remote access / API gateway
 * listeners, and the plugin installer tool (fetches packages from a registry).
 */
export const DISABLED_PLUGINS = [
  'session-telemetry-otel', 'command-feedback',
  'deepseek-account', 'llm-deepseek', 'llm-deepseek-account', 'deepseek-llm-api-extensions',
  'session-log-deepseek', 'plugin-package-inventory-deepseek',
  'web-search-deepseek', 'web-deepseek-api',
  'remote-access', 'tool-plugin-manager',
  // The API gateway serves remote access only. With remote access off it waits for that service
  // forever, and dsh logs "1 entry did not activate" on every start.
  'typert-gateway',
];
/** Web search/fetch: off unless the user opts in with `config set web_search true`. */
export const OR_SEARCH_ID = 'openrouter-web-search';
export const OR_FETCH_ID = 'openrouter-web-fetch';
export const WEB_PLUGINS = ['tool-web', 'web-fetch-http', 'web'];
/** With web tools on, the local anonymous fetcher stays off: both tools run through OpenRouter only. */
export const LOCAL_WEB_PLUGINS = ['web-fetch-http'];

/** The OpenRouter web provider plugin BS ships (see harness-plugin/bs-openrouter-web.mjs). */
export function openRouterWebPluginPath(): string {
  return join(PACKAGE_ROOT, 'harness-plugin', 'bs-openrouter-web.mjs');
}

/** Web tools run only when opted in and the sandbox is not strict (strict blocks all tool network). */
/**
 * The user's web setting, or the default. Web tools are on for OpenRouter, OpenCode and OpenCode Go models: all search and
 * fetch through the OpenRouter key (openrouter-web plugin), whatever the chat provider is.
 */
export function webToolsWanted(cfg: BsConfig): boolean {
  return cfg.webTools ?? WEB_BY_DEFAULT.has(cfg.provider);
}
const WEB_BY_DEFAULT = new Set(['openrouter', 'opencode', 'opencode-go']);

export function webToolsOn(cfg: BsConfig): boolean {
  return webToolsWanted(cfg) && !isStrict(cfg.sandbox);
}

/** The OpenRouter model that runs the web server tools. Pure; exported for tests. */
export function webModelFor(cfg: BsConfig): string {
  if (cfg.webModel?.trim()) return cfg.webModel.trim();
  if (cfg.provider === 'openrouter' && cfg.model) return wireModel('openrouter', cfg.model, cfg.modelVariant);
  return DEFAULT_CONFIG.model;
}

/** One-line web tools status for doctor, /status and `config show`. Pure; exported for tests. */
export function webStatus(cfg: BsConfig, hasOpenRouterKey: boolean): string {
  if (!webToolsWanted(cfg)) return 'off (web_search = false)';
  if (!webToolsOn(cfg)) return 'off (strict sandbox blocks tool network)';
  if (!hasOpenRouterKey) return 'ON but no OpenRouter key: web_search/web_fetch fail until you add one (`login openrouter`)';
  return `ON via OpenRouter server tools (model ${webModelFor(cfg)}): the agent can search and fetch public URLs`;
}

/** Harness plugins BS turns off for this config. */
export function disabledPlugins(cfg: BsConfig): string[] {
  return [...DISABLED_PLUGINS, ...(webToolsOn(cfg) ? LOCAL_WEB_PLUGINS : WEB_PLUGINS)];
}

/** Which model the ACP session boots on. Image prompts are advertised only when it accepts images. */
export function bootTarget(cfg: BsConfig, _hasOpenRouterKey = true): FallbackTarget {
  const selected = { provider: cfg.provider, model: wireModel(cfg.provider, cfg.model, cfg.modelVariant) };
  if (isVisionModel(cfg.provider, cfg.model, cfg)) return selected;
  // Boot only: the ACP session advertises image input when it starts on a vision model. BS selects
  // the user's model right after, before any request; no prompt is ever sent to the boot model.
  const own = modelsFor(cfg.provider, cfg).find((m) => m.vision);
  return own ? { provider: cfg.provider, model: own.id } : selected;
}

/** Thrown when an image prompt meets a model that cannot (or is not confirmed to) take images. */
export class ImageInputError extends Error {
  code = 'NO_IMAGE_INPUT' as const;
  constructor(message: string, public support: 'no' | 'unknown', public candidates: FallbackTarget[]) { super(message); }
}
/** The clear message for an image the selected model cannot take, with what the user can do. */
export function imageInputMessage(cfg: BsConfig, support: 'no' | 'unknown'): string {
  const what = support === 'unknown'
    ? `BS could not confirm that ${formatTarget({ provider: cfg.provider, model: cfg.model }, '')} accepts images (it is not in the OpenRouter catalog BS has)`
    : `${formatTarget({ provider: cfg.provider, model: cfg.model }, '')} does not accept images`;
  // B26: never suggest setting vision_model when it is already set; say what the set one does instead.
  const vt = cfg.visionModel ? visionTarget(cfg) : undefined;
  const vref = vt ? formatTarget(vt, '') : '';
  const visionHint = !vt ? ''
    : imageSupport(vt.provider, vt.model, cfg) === 'yes'
      ? `Your vision_model ${vref} takes images: pick it for this turn below, or switch to it with /model ${vt.provider}:${vt.model} (headless runs use it on their own, with a notice).`
      : vt.provider === 'openrouter'
        ? `Your vision_model ${vref} is not a known image model either: pick one from \`${COMMAND} models --vision\` and set it with \`${COMMAND} config set vision_model <id>\`.`
        : `Your vision_model ${vref} is not marked as taking images either: mark it with \`${COMMAND} providers vision ${vt.provider} ${vt.model}\`, or set another with \`${COMMAND} config set vision_model <provider:model>\`.`;
  if (vt) {
    const mark = cfg.provider === 'openrouter' ? '' : `If ${cfg.model} does take images, mark it: \`${COMMAND} providers vision ${cfg.provider} ${cfg.model}\`. `;
    return `${what}; the image was not sent and BS did not switch models. ${mark}${visionHint}`;
  }
  const hint = cfg.provider === 'openrouter'
    ? `Pick a vision model (--model, or /model in the TUI), set one for image turns with \`${COMMAND} config set vision_model <id>\` (used only when you set it, with a notice), or send text only.`
    : `If it does take images, mark it: \`${COMMAND} providers vision ${cfg.provider} ${cfg.model}\`. Or set \`${COMMAND} config set vision_model ${cfg.provider}:<model>\`, or pick another model.`;
  return `${what}; the image was not sent and BS did not switch models. ${hint}`;
}

/**
 * Per model, exactly the reasoning levels BS may send (reasoning.ts): OpenRouter's listed efforts, or what
 * the user declared for a BYO model; `false` = never send a reasoning parameter. Never the harness catalog's guess.
 */
function providerEntry(baseURL: string, keyRef: string | undefined, models: ModelInfo[], efforts: (id: string) => Record<string, string | null> | false, extra: Record<string, unknown> = {}): unknown {
  const api = String(extra.api ?? 'openai-completions');
  return {
    // A local noKey provider must NOT declare a credential ref: stock llm-pi-ai throws
    // MISSING_CREDENTIAL for a named ref it cannot resolve, and the bridge has no key to
    // hand it. Omitting apiKeyEnv defers to pi-ai native discovery (no key needed).
    ...(keyRef ? { apiKeyEnv: keyRef } : {}),
    api,
    baseURL,
    ...(api === 'openai-completions' || api === 'openai-responses' ? { compat: { supportsDeveloperRole: false } } : {}),
    retryPolicy: { mode: 'normal', maxRetries: 2, backoff: { initialDelayMs: 1500, maxDelayMs: 6000 } },
    models: models.map((m) => ({ id: m.id, ...(m.name ? { name: m.name } : {}), ...(m.contextWindow ? { contextWindow: m.contextWindow } : {}), input: m.vision ? ['text', 'image'] : ['text'], reasoningEfforts: efforts(m.id) })),
    ...extra,
  };
}

/** Live-child cap the backend gets: max_subagents, tightened to max_agents - 1 when a total cap is set.
 *  The harness schema needs at least 1; max_agents = 1 removes the delegation tools instead (below). */
export function childAgentCap(cfg: BsConfig): number {
  const subagents = Math.max(1, cfg.maxSubagents || 40);
  return cfg.maxAgents > 0 ? Math.max(1, Math.min(subagents, cfg.maxAgents - 1)) : subagents;
}

/** True when the user capped the session at the main agent: no subagent, fork, team or workflow tools. */
export function soloAgent(cfg: BsConfig): boolean {
  return cfg.maxAgents === 1;
}

/** Delegation tool plugins; all off when max_agents is 1 (the runtime and spawn/fork providers stay). */
const DELEGATION_PLUGINS = ['tool-subagent', 'tool-subagent-fork', 'tool-subagent-control', 'agent-team', 'tool-agent-team', 'tool-workflow', 'workflow-ptc'];

export function buildPatch(cfg: BsConfig, mode: ModeDef, cwd = process.cwd(), bridge = bridgeEnabled(), hasOpenRouterKey = true): unknown[] {
  const providers: Record<string, unknown> = {
    // Curated and referenced only. The picker reads the live cache itself; dumping it here makes every boot parse it.
    openrouter: providerEntry(OPENROUTER_BASE, harnessKeyRef('openrouter'), modelsFor('openrouter', cfg, false), (id) => reasoningFor('openrouter', id, cfg).wire),
  };
  for (const [name, pc] of Object.entries(cfg.providers)) {
    if (pc.native) { providers[name] = {}; continue; }
    if (!pc.baseURL) continue;
    // OpenCode rejects a request that has no x-opencode-session. The bundled adapter does not add one.
    let opencode = false;
    try { opencode = /(^|\.)opencode\.ai$/i.test(new URL(pc.baseURL).hostname); } catch { /* a bad base URL is reported when the request is sent */ }
    // A noKey (local) provider has no credential ref and no key to send over the bridge.
    // Two stock DSH requirements must be met without a secret:
    //  1. Do not declare apiKeyEnv (stock throws MISSING_CREDENTIAL for an unresolvable named ref).
    //  2. pi-ai's openai-completions API requires an authorization header; its native discovery
    //     treats any such header as "unused" and sends it through. This is the documented
    //     stock way to talk to a local OpenAI-compatible server (real_dsh.py uses Bearer local).
    // Together these let plain `bscode --provider <local>` work with the bridge ON: the reason
    // the old BS_NO_BRIDGE wrapper existed is now gone.
    const needsKey = providerNeedsKey(name, cfg);
    const keyRef = needsKey ? harnessKeyRef(name) : undefined;
    const headers: Record<string, string> = {
      ...(!needsKey ? { authorization: 'Bearer local' } : {}),
      ...(pc.headers ?? {}),
      ...(opencode ? { 'x-opencode-session': 'dsh' } : {}),
    };
    providers[name] = providerEntry(pc.baseURL, keyRef, modelsFor(name, cfg), (id) => reasoningFor(name, id, cfg).wire, {
      ...(pc.api ? { api: pc.api } : {}),
      ...(Object.keys(headers).length ? { headers } : {}),
    });
  }
  if (cfg.provider !== 'openrouter' && !providers[cfg.provider]) providers[cfg.provider] = {};
  const boot = bootTarget(cfg, hasOpenRouterKey);
  const solo = soloAgent(cfg);
  const childCap = childAgentCap(cfg);
  const persona = [
    `You are ${NAME}, a terminal coding agent running in the user's workspace, powered by the {{model}} model.`,
    `Be direct and concise. Read the code before changing it, make focused edits, and verify with the project's own tests or commands.`,
    `When a bundled skill matches the task, load it with the skill tool before acting.`,
    `Shell commands run offline in a sandbox unless the user allows network for that command; if a command needs the network, say so instead of retrying.`,
    ...(!solo ? [`Use subagents to break down and parallelize multi-part work thoroughly and faster; you can run up to ${childCap} concurrent subagent${childCap === 1 ? '' : 's'} at once.`] : []),
    ...(cfg.rules?.trim() ? [`\n\nUser rules (follow them):\n${cfg.rules.trim()}`] : []),
  ].join(' ');
  const plan = subagentPlan(cfg);
  const ptc = cfg.harnessMode !== 'standard';
  // Stock PTC fork children always inherit the parent model (that is the point: the
  // byte-identical request prefix stays cacheable), so fork is on in PTC mode regardless of
  // the user's subagent model setup. In standard mode keep the old rule (fork only when
  // children are pinned to the parent).
  const off = [...disabledPlugins(cfg), ...(solo ? DELEGATION_PLUGINS : ptc || plan.pinned ? [] : ['tool-subagent-fork'])];
  const web = webToolsOn(cfg);
  const subTool = (t: SubagentTool) => ({ provider: 'spawn', toolName: t.toolName, ...(t.route.provider || t.route.model || t.route.reasoningEffort ? { agentOptions: { ...t.route, ...(t.route.provider ? { provider: harnessProvider(t.route.provider) } : {}) } } : {}) });
  const [mainTool, ...extraTools] = plan.tools;
  const model = wireModel(cfg.provider, cfg.model, cfg.modelVariant);
  const spill = spillRoot();
  return [
    { id: 'llm-pi-ai', config: { providers } },
    // Stock PTC preset, verbatim from apps/cli/config/examples/ptc.yml: native executor off,
    // PTC executor on, pre-apply_patch tool set. On by default; --harness-mode standard opts out.
    ...(ptc ? [
      { id: 'tool-executor-native', disabled: true },
      { id: 'tool-executor-ptc', disabled: false },
      { id: 'tool-fs', config: { applyPatch: false } },
    ] : []),
    // Stock team-mode preset from apps/cli/config/examples/team-mode.yml: new root sessions
    // start with teamwork on. The per-session toggle (team/mode) and saved mode still win.
    ...(cfg.team !== false && !solo ? [{ id: 'agent-team', config: { defaultEnabled: true } }] : []),
    // Same credential file the harness app uses, so a sign-in route resolves.
    ...(harnessDir() ? [{ id: 'credentials', config: { path: join(harnessDir()!, '.credentials.yaml') } }] : []),
    // Same tree the harness app lists. Isolated homes keep their own root.
    { id: 'session-persistence-jsonl', config: { root: sharedSessionsRoot() } },
    { id: 'acp', config: { provider: harnessProvider(boot.provider), model: boot.model } },
    { id: 'agent-default-model', config: { provider: harnessProvider(cfg.provider), model } },
    // Subagents: plain `subagent` per the user's setup; options add one tool each (subagent_<name>).
    // max_agents 1 leaves no delegation tools at all: the session is the main agent only.
    ...(solo ? [] : [
      { id: 'tool-subagent', config: subTool(mainTool) },
      ...(extraTools.length ? [{ insert: extraTools.map((t) => ({ id: `bs-${t.toolName.replaceAll('_', '-')}`, name: '@deepseek-ai/dsh-tool-subagent', config: subTool(t) })) }] : []),
    ]),
    // Nothing phones home: telemetry, vendor login/upload, remote listeners, plugin installer.
    ...off.map((id) => ({ id, disabled: true })),
    // With the bridge, PLAN is the harness's own plan mode (its prompt section asks the model to
    // submit the plan through exit_plan_mode), switched in place, so the persona stays mode-neutral.
    { id: 'system-prompt', config: { includeHarnessIdentity: false, personaPrefix: persona, personaSuffix: bridge ? '' : mode.guidance ?? '' } },
    // Only BS's own skill folders unless the user opts into the shared .agents ones.
    // One fixed spill root in BS's temp area instead of a new dsh-spill-* folder in the OS temp dir per
    // start; BS sweeps it by age (the backend's own sweep would also empty other runs' folders).
    // Web tools (opt-in): the harness's own web_search/web_fetch tools, both served by OpenRouter's
    // server tools through the user's OpenRouter key (credential ref only; never a key in this file).
    ...(web ? [
      { id: 'web', config: { searchProvider: OR_SEARCH_ID, fetchProvider: OR_FETCH_ID } },
      { id: 'tool-web', config: { fetch: true, searchTimeoutMs: 90000, fetchTimeoutMs: 90000 } },
      { insert: [{ id: 'bs-openrouter-web', name: pathToFileURL(openRouterWebPluginPath()).href, config: {
        baseURL: OPENROUTER_BASE, keyRef: harnessKeyRef('openrouter'), model: webModelFor(cfg),
      } }] },
    ] : []),
    // The harness refuses a subagent past this many live ones (its default is 8), so a wide fan-out failed.
    // max_agents counts the main agent too: it caps children at max_agents - 1 (1 disables delegation above).
    { id: 'subagent', config: { maxActiveSubagents: childCap } },
    // 0 keeps the backend's own threshold (0.8 of the window). A lower compact_threshold fires
    // sooner — on a local model, while the cached prefix is still warm. The plugin rejects a
    // threshold at or under its 16% retention ratio, so the floor is 17.
    ...(cfg.compactThreshold > 0 ? [{ id: 'compaction-basic', config: { thresholdRatio: Math.min(95, Math.max(17, cfg.compactThreshold)) / 100 } }] : []),
    ...(spill ? [{ id: 'spill-local', config: { root: spill, cleanupPeriodDays: 0 } }] : []),
    { id: 'skill-filesystem', config: { includeDefaultRoots: false, customSkillDirs: skillRoots(cwd, !!cfg.agentsSkills).map((r) => r.path) } },
    ...(bridge ? [{ insert: [{ id: 'bs-bridge', name: pathToFileURL(bridgePluginPath()).href, config: {
      home: paths.home, userHome: homedir(), cwd,
      toolNetwork: !!cfg.toolNetwork && !isStrict(cfg.sandbox), strict: isStrict(cfg.sandbox), bsMode: mode.id,
      allow: cfg.permissions?.allow ?? [], deny: cfg.permissions?.deny ?? [],
    } }] }] : []),
  ];
}

let swept = false;
/** Age out BS's spill root once per process, after startup work (best effort, never blocks a turn). */
function sweepSpillOnce(): void {
  if (swept) return;
  swept = true;
  const root = spillRoot();
  if (root) setTimeout(() => { try { sweepSpillRoot(root); } catch { /* best effort */ } }, 2000).unref();
  // The temp folders of earlier runs that were killed before their backend could clean up.
  setTimeout(() => { try { sweepRunTmp(); } catch { /* best effort */ } }, 2500).unref();
}

/** This process's backend temp folder (TMPDIR for the backend), removed again at exit. */
let backendTmp: string | null | undefined;
function backendTmpDir(): string | undefined {
  if (backendTmp === undefined) {
    backendTmp = runTmp() ?? null;
    const dir = backendTmp;
    if (dir) process.once('exit', () => { try { clearRunTmp(dir); } catch { /* best effort */ } });
  }
  return backendTmp ?? undefined;
}

/** Key for a provider+model pair in Harness.registered. */
export function modelKey(provider: ProviderId, model: string): string { return `${provider}|${model}`; }

/** Every provider+model the backend registers for this config (what setModel can switch to in place). */
export function registeredModels(cfg: BsConfig): Set<string> {
  const out = new Set<string>();
  for (const p of ['openrouter', ...Object.keys(cfg.providers ?? {})] as ProviderId[]) for (const m of modelsFor(p, cfg, p !== 'openrouter')) out.add(modelKey(p, m.id));
  return out;
}

export function writePatch(cfg: BsConfig, mode: ModeDef, cwd = process.cwd(), bridge = bridgeEnabled(), hasOpenRouterKey = true): string {
  ensureHome();
  const text = `# Generated by ${NAME} on every launch. Edits are overwritten; use ${paths.config}.\n# Contains no secrets: keys reach the harness over the bridge pipe (or env without the bridge).\n` + yaml.dump(buildPatch(cfg, mode, cwd, bridge, hasOpenRouterKey), { lineWidth: 200 });
  writeFileSync(paths.patch, text, { mode: 0o600 });
  chmodSync(paths.patch, 0o600);
  return paths.patch;
}

/** Env names that can carry a secret. Removed from the harness process (and so from every tool it runs). */
export const SECRET_ENV = /KEY|TOKEN|SECRET|PASSW|CREDENTIAL|COOKIE/i;
/**
 * Values that carry a secret under an innocent name: a known token shape, or an embedded
 * assignment to a secret-named variable (env snapshots, exported shell functions).
 */
export const SECRET_VALUE = /\b(sk-or-v1-[A-Za-z0-9]{8}|sk-(proj-|ant-)?[A-Za-z0-9_-]{20}|gh[pousr]_[A-Za-z0-9]{20}|github_pat_[A-Za-z0-9_]{20}|xox[abpr]-[A-Za-z0-9-]{10}|AKIA[0-9A-Z]{16}|gsk_[A-Za-z0-9]{20})|\b[A-Za-z_][A-Za-z0-9_]*(KEY|TOKEN|SECRET|PASSW|CREDENTIAL|COOKIE)[A-Za-z0-9_]*\s*=/i;
/** True when an env entry must not reach the harness or its tools. */
export function isSecretEnv(name: string, value: string | undefined, keys: string[] = []): boolean {
  if (SECRET_ENV.test(name)) return true;
  if (!value) return false;
  if (SECRET_VALUE.test(value)) return true;
  return keys.some((k) => k.length >= 8 && value.includes(k));
}

/**
 * Child env. Secrets never ride in the harness env when the bridge is on: provider keys are sent
 * over the private bridge pipe, so a tool subprocess (bash, skills, MCP) cannot read them from env.
 * Without the bridge, only the BS_KEY_* refs the harness resolves are set.
 */
export function harnessEnv(cfg: BsConfig, mode: ModeDef, keys: Record<string, string>, viaBridge: boolean): NodeJS.ProcessEnv {
  const env: NodeJS.ProcessEnv = {};
  const known = Object.values(keys);
  for (const [k, v] of Object.entries(process.env)) if (!isSecretEnv(k, v, known)) env[k] = v;
  env.DSH_HOME = paths.harnessHome;
  env.DSH_TELEMETRY_MODE = 'off';
  // Belt and braces: if any exporter survives, it points at a closed local port.
  env.DSH_TELEMETRY_OTLP_URL = 'http://127.0.0.1:9/disabled';
  env.DSH_PERMISSION_MODE = presetFor(mode, cfg.sandbox);
  // The harness runs from its own home, so it never loads the project's or the user's .env files.
  env.BS_PROJECT_DIR = env.BS_PROJECT_DIR ?? process.cwd();
  if (!viaBridge) for (const [p, k] of Object.entries(keys)) env[harnessKeyRef(p)] = k;
  return env;
}

/** Redacting log sink: keys never reach harness.log even if the harness prints them. */
export function redactingStream(secrets: () => string[]): Transform {
  return new Transform({
    transform(chunk: Buffer, _enc, cb) { cb(null, redact(chunk.toString('utf8'), secrets())); },
  });
}

export type PermissionAnswer = 'allow_once' | 'allow_always' | 'reject';
export interface PermissionAsk {
  /** Unique per request; the UI queues asks by id. */
  id?: string;
  /** Who asks: undefined for the main agent, else e.g. "subagent 1a2b3c4d". */
  source?: string;
  title: string;
  kind?: string;
  /** Why BS is asking: network, escalation, destructive, unknown, privileged or other. */
  askKind?: AskKind;
  detail?: string;
  /** What the ask is about, short: the command or the file path. */
  target?: string;
  options: acp.PermissionOption[];
  resolve: (optionId: string | null) => void;
}

/** BS's own "allow for this session" option on ASK-mode prompts (answered to the harness as allow-once). */
const BS_ALWAYS = 'bs-allow-session';

/** What the bridge's shell guard found in a command it sent for approval. */
export interface GuardInfo {
  /** The tool call the finding belongs to (newer bridges), and whether a subagent made it. */
  callId?: string;
  sessionId?: string;
  subagent?: boolean;
  kind?: 'destructive' | 'network' | 'unknown' | 'privileged' | 'deny' | 'edit' | 'shell' | 'web';
  path?: string;
  /** ASK-mode edits: a few lines of what would be written. */
  preview?: string;
  rule?: string;
  tool?: string;
  network?: string[];
  destructive?: string[];
}
export type AskKind = 'network' | 'escalation' | 'destructive' | 'unknown' | 'privileged' | 'edit' | 'shell' | 'web' | 'other';
export const ASK_TITLES: Partial<Record<AskKind, string>> = {
  network: 'Network access: this command needs the internet (shell commands run offline by default)',
  escalation: 'Sandbox escalation: run outside the sandbox',
  destructive: 'Destructive command: BS asks before running it',
  unknown: 'BS cannot fully read this command: approve to run it',
  privileged: 'Privileged command (sudo/su): approve to run it',
  edit: 'ASK mode: edit this file?',
  shell: 'ASK mode: run this command?',
  web: 'ASK mode: search or fetch the web (through OpenRouter)?',
};
/** Classify a permission ask: an escalation out of the sandbox, a guard finding, or something else. Pure; exported for tests. */
export function classifyAsk(tc: { title?: string; rawInput?: unknown }, g?: GuardInfo | null): AskKind {
  const raw = tc.rawInput && typeof tc.rawInput === 'object' ? tc.rawInput as Record<string, unknown> : {};
  const text = `${tc.title ?? ''} ${JSON.stringify(raw)}`;
  if (raw.sandbox_permissions || raw.sandboxPermissions || raw.escalate || /escalat|outside (the )?sandbox|without (the )?sandbox|require_escalated|unsandboxed/i.test(text)) return 'escalation';
  if (g?.kind && g.kind !== 'deny') return g.kind;
  return 'other';
}

/** MCP servers from settings, in ACP form (absolute command, env and headers as name/value lists). */
export function acpMcpServers(cfg: BsConfig): acp.McpServer[] {
  const out: acp.McpServer[] = [];
  for (const [name, s] of Object.entries(cfg.mcpServers ?? {})) {
    if (s.enabled === false) continue;
    const env = Object.entries(s.env ?? {}).map(([n, value]) => ({ name: n, value: String(value) }));
    const headers = Object.entries(s.headers ?? {}).map(([n, value]) => ({ name: n, value: String(value) }));
    if (s.url) out.push({ type: 'http', name, url: s.url, headers } as acp.McpServer);
    else if (s.command) out.push({ name, command: resolveCommand(s.command), args: s.args ?? [], env } as acp.McpServer);
  }
  return out;
}
function resolveCommand(cmd: string): string {
  if (cmd.includes('/')) return cmd;
  for (const dir of (process.env.PATH ?? '').split(':')) {
    const p = join(dir, cmd);
    if (dir && existsSync(p)) return p;
  }
  return cmd;
}

/**
 * The harness also reads DSH_HOME/.env. BS never takes keys from .env files, so a file left
 * there by an older version is renamed out of the way (kept, not deleted).
 */
export function disableHarnessDotenv(): void {
  const f = join(paths.harnessHome, '.env');
  if (existsSync(f)) { try { renameSync(f, f + '.disabled-by-bscode'); } catch { /* best effort */ } }
}

/** The harness asks BS to review a plan (exit_plan_mode in PLAN). */
export interface PlanReview {
  plan: string;
  /** true: approve, leave PLAN for ASK and let the turn continue. false: stay in PLAN; the turn ends. */
  resolve: (approve: boolean) => void;
}

/** JSON-lines request/response channel to the bs-bridge harness plugin (fd 3). */
export class Bridge extends EventEmitter {
  ready = false;
  private seq = 0;
  private pending = new Map<number, { resolve: (v: any) => void; reject: (e: Error) => void }>();
  private buf = '';
  constructor(private sock: Duplex) {
    super();
    sock.on('data', (c: Buffer) => {
      this.buf += c.toString('utf8');
      let nl: number;
      while ((nl = this.buf.indexOf('\n')) >= 0) {
        const line = this.buf.slice(0, nl); this.buf = this.buf.slice(nl + 1);
        let msg: any;
        try { msg = JSON.parse(line); } catch { continue; }
        if (msg.id !== undefined) {
          const p = this.pending.get(msg.id);
          if (!p) continue;
          this.pending.delete(msg.id);
          if (msg.ok) p.resolve(msg.result); else p.reject(new Error(msg.error));
        } else if (msg.op === 'hello') { this.ready = true; this.emit('ready'); }
        else this.emit(msg.op, msg);
      }
    });
    const fail = () => { for (const p of this.pending.values()) p.reject(new Error('backend bridge closed')); this.pending.clear(); this.ready = false; };
    sock.on('close', fail);
    sock.on('error', fail);
  }
  waitReady(ms: number): Promise<boolean> {
    if (this.ready) return Promise.resolve(true);
    return new Promise((resolve) => {
      const t = setTimeout(() => { this.off('ready', on); resolve(false); }, ms);
      const on = () => { clearTimeout(t); resolve(true); };
      this.once('ready', on);
    });
  }
  call<T = any>(op: string, args: Record<string, unknown> = {}, timeoutMs = 10000): Promise<T> {
    if (!this.ready) return Promise.reject(new Error('backend bridge not ready'));
    const id = ++this.seq;
    return new Promise<T>((resolve, reject) => {
      const t = setTimeout(() => { this.pending.delete(id); reject(new Error(`bridge ${op} timed out`)); }, timeoutMs);
      this.pending.set(id, { resolve: (v) => { clearTimeout(t); resolve(v); }, reject: (e) => { clearTimeout(t); reject(e); } });
      this.sock.write(JSON.stringify({ id, op, ...args }) + '\n');
    });
  }
}

export interface HarnessEvents {
  update: (u: acp.SessionNotification['update']) => void;
  permission: (ask: PermissionAsk) => void;
  notice: (text: string, level: 'info' | 'warn' | 'error') => void;
  config: (opts: acp.SessionConfigOption[]) => void;
  exit: (code: number | null) => void;
}

export class Harness extends EventEmitter {
  child?: ChildProcess;
  conn?: acp.ClientSideConnection;
  sessionId?: string;
  configOptions: acp.SessionConfigOption[] = [];
  agentName = '';
  mode: ModeDef;
  bridge?: Bridge;
  private log?: WriteStream;
  private stopping = false;
  /** Hourly expiry pass over ~/.bs/kv-cache while the backend runs (see kvcache.ts). */
  private kvSweep?: ReturnType<typeof setInterval>;

  constructor(public cfg: BsConfig, public cwd: string) {
    super();
    this.mode = getMode(cfg.mode);
  }

  /** Keys handed to the harness for this process (by provider name). Kept for log redaction. */
  private keys: Record<string, string> = {};
  /** Last command the bridge flagged (destructive, network, ...); labels the permission ask that follows it. */
  private lastGuard: (GuardInfo & { command: string; at: number }) | null = null;
  /** Older harnesses send no call id with a guard: then the last guard labels the next ask. */
  private lastGuardFallback = true;
  /** Guard findings by tool call id: overlapping asks each show their own command. */
  private guards = new Map<string, GuardInfo & { command: string; at: number }>();
  /** Asks waiting for the user, by PermissionAsk id; bridge approval ids -> PermissionAsk ids. */
  openAsks = new Map<string, PermissionAsk>();
  private subAsks = new Map<string, string>();
  private askSeq = 0;
  /** Set once a guard's call id matched an ACP tool call id: then ids are trusted over recency. */
  private idsMatch = false;
  /** The model the ACP session booted on; image prompts are available only when it accepts images. */
  imagesEnabled = false;
  /** provider|model pairs the running backend was started with (see registeredModels). */
  registered = new Set<string>();
  /** Per prompt: the model asked for, every model that failed (and why), and the one that answered (wire ids). */
  requested?: FallbackTarget;
  attempts: { provider: ProviderId; model: string; error: string; code: string }[] = [];
  lastUsed?: FallbackTarget;

  /** Delegation tools under the current setup, by tool name (the picked setup goes on the subagent line). */
  subagentTools = new Map<string, SubagentTool>();

  async start(resumeId?: string, forceNoBridge = false): Promise<void> {
    mark('harness.start');
    const useBridge = !forceNoBridge && bridgeEnabled();
    this.keys = allKeys(this.cfg);
    const hasOR = !!this.keys.openrouter;
    // Register every model this session used too: resuming a session whose last model is no
    // longer configured (e.g. a paid :nitro pick, then a free model) fails in the harness.
    if (!resumeId) this.sessionTargets = [];
    const pcfg = { ...this.cfg, sessionTargets: this.sessionTargets };
    // Reasoning levels come from OpenRouter's model list: fetch it when the cache lacks a model BS may send to (offline: cache, snapshot, else no effort).
    await ensureReasoningData(pcfg);
    const patch = writePatch(pcfg, this.mode, this.cwd, useBridge, hasOR);
    this.registered = registeredModels(pcfg);
    const boot = bootTarget(this.cfg, hasOR);
    ensureHome();
    adoptPrivateSessions();
    // The server writes slot files on save; BS deletes them past kv_cache_ttl. Inline so a short
    // headless run still sweeps — it is a readdir plus a stat per file.
    try { sweepKvCache(this.cfg.kvCacheTtl ?? 12); } catch { /* best effort */ }
    clearInterval(this.kvSweep);
    this.kvSweep = setInterval(() => { try { sweepKvCache(this.cfg.kvCacheTtl ?? 12); } catch { /* best effort */ } }, 3600_000);
    this.kvSweep.unref();
    // The watch file is shared by every session and outlives this one: only the saved global cap goes in it,
    // never a --session or project cap.
    installDesktopWatch(pathToFileURL(join(PACKAGE_ROOT, 'harness-plugin', 'session-watch.mjs')).href, childAgentCap(loadConfig()));
    this.log = createWriteStream(join(paths.logs, 'harness.log'), { flags: 'a', mode: 0o600 });
    try { chmodSync(join(paths.logs, 'harness.log'), 0o600); } catch { /* best effort */ }
    this.log.write(`\n--- ${new Date().toISOString()} start mode=${this.mode.id} model=${this.cfg.provider}:${this.cfg.model} boot=${boot.provider}:${boot.model} bridge=${useBridge}\n`);
    this.stopping = false;
    disableHarnessDotenv();
    sweepSpillOnce();
    const plan = subagentPlan(this.cfg);
    this.subagentTools = new Map(plan.tools.map((t) => [t.toolName, t]));
    try { writeFileSync(join(paths.home, 'stream.jsonl'), ''); } catch { /* the committed reply still arrives */ }
    patchAcpImageCheck();
    mark('harness.spawn');
    const child = spawn(process.execPath, ['--import', pathToFileURL(join(dirname(fileURLToPath(import.meta.url)), 'policy-hook.js')).href, dshBin(), '--profile', 'acp', '--patch', patch], {
      // Not the project folder: the harness loads <cwd>/.env into its environment, and BS takes
      // keys only from its own store or real env vars. Sessions still get the project as cwd.
      cwd: paths.harnessHome,
      env: { ...harnessEnv(this.cfg, this.mode, this.keys, useBridge), ...(backendTmpDir() ? { TMPDIR: backendTmpDir() } : {}), BS_PROJECT_DIR: this.cwd, BS_SUBAGENTS: hookPayload(plan), BS_COMPILE_CACHE: paths.compileCache, BS_STREAM_FILE: join(paths.home, 'stream.jsonl'), ...(useBridge ? { BS_BRIDGE_FD: '3', BS_BRIDGE_HOME: paths.home } : {}) },
      stdio: useBridge ? ['pipe', 'pipe', 'pipe', 'pipe'] : ['pipe', 'pipe', 'pipe'],
      // Its own process group: a terminal hangup or Ctrl+C reaches BS, which then closes the backend
      // through stdin so it exits cleanly (and removes its temp folders). Killed with the group, it
      // left a dsh-subprocess-* folder behind. If BS itself dies, the backend still sees stdin close.
      detached: true,
    });
    this.child = child;
    loadAcp().catch(() => undefined); // awaited (and any error raised) below
    this.bridge = useBridge && child.stdio[3] ? new Bridge(child.stdio[3] as Duplex) : undefined;
    this.bridge?.on('question', (q: { qid: string; plan: string }) => this.onPlanReview(q));
    this.bridge?.on('approval', (a) => this.onSubagentApproval(a));
    this.bridge?.on('approval-closed', (a: { aid: string }) => this.closeAsk(a.aid));
    this.bridge?.on('dropped', (d: { turn: number; seqs: number[] }) => this.log?.write(`[bridge] failed turn ${d.turn} removed from context (surface seqs ${JSON.stringify(d.seqs)})\n`));
    this.bridge?.on('drop-failed', (d: { error: string }) => {
      this.log?.write(`[bridge] drop failed: ${d.error}\n`);
      this.emit('notice', `could not remove the failed attempt from context (${shortErr(d.error)}); the fallback model may see it`, 'warn');
    });
    this.bridge?.on('guard', (g: GuardInfo & { command?: string }) => {
      const command = redact(g.command ?? '', Object.values(this.keys));
      if (g.kind === 'deny') { this.emit('notice', `blocked by your deny rule ${g.rule ?? ''}`, 'warn'); this.log?.write(`[bridge] deny rule ${g.rule} blocked ${g.tool}\n`); return; }
      this.lastGuard = { ...g, command, at: Date.now() };
      if (g.callId) {
        this.lastGuardFallback = false;
        this.guards.set(g.callId, this.lastGuard);
        if (this.guards.size > 200) this.guards.delete(this.guards.keys().next().value!);
      }
      this.log?.write(`[bridge] ${g.kind ?? 'destructive'} ${g.kind === 'edit' ? `edit of ${g.path ?? '?'}` : g.kind === 'web' ? `${g.tool ?? 'web'} ${(g.path ?? '').slice(0, 200)}` : 'command'} needs approval${g.kind === 'edit' || g.kind === 'web' ? '' : `: ${command.slice(0, 200)}`}\n`);
    });
    child.stderr!.pipe(redactingStream(() => Object.values(this.keys))).pipe(this.log, { end: false });
    child.on('exit', (code) => {
      this.log?.write(`--- exit ${code}\n`);
      if (!this.stopping) this.emit('exit', code);
    });
    if (this.bridge) {
      // Keys go over the private bridge pipe before any model call; the harness env carries none.
      const ready = await this.bridge.waitReady(20000);
      if (!ready) {
        this.log.write('[bridge] did not load; restarting without it (keys by env)\n');
        this.emit('notice', 'backend bridge did not load; running without it (mode changes restart the backend)', 'warn');
        await this.stop();
        return this.start(resumeId, true);
      }
      mark('bridge.ready');
      const refs: Record<string, string> = {};
      for (const [p, k] of Object.entries(this.keys)) refs[harnessKeyRef(p)] = k;
      await this.bridge.call('keys', { keys: refs });
    }
    const sdk = await loadAcp();
    const stream = sdk.ndJsonStream(Writable.toWeb(child.stdin!) as WritableStream<Uint8Array>, Readable.toWeb(child.stdout!) as ReadableStream<Uint8Array>);
    this.conn = new sdk.ClientSideConnection(() => ({
      requestPermission: (req) => this.onPermission(req),
      sessionUpdate: async (n) => {
        if (n.update.sessionUpdate === 'config_option_update') {
          this.configOptions = (n.update as { configOptions: acp.SessionConfigOption[] }).configOptions;
          this.emit('config', this.configOptions);
        }
        if (process.env.BS_DEBUG_ACP) this.log?.write(`[acp] ${redact(JSON.stringify(n.update), Object.values(this.keys))}\n`);
        if (n.update.sessionUpdate === 'tool_call') this.guardStep(n.update as { title?: string; rawInput?: unknown });
        this.emit('update', n.update);
        if (n.update.sessionUpdate === 'tool_call') {
          // Which subagent setup the model picked (the tool name is the option). It goes on the subagent's own line,
          // not a notice row; with one setup the line already names the model, so there is nothing to add.
          const u = n.update as { title?: string; toolCallId?: string };
          const t = this.subagentTools.get(String(u.title ?? ''));
          if (t) {
            this.log?.write(`[subagent] ${t.toolName} -> ${t.label}\n`);
            if (this.subagentTools.size > 1 && u.toolCallId) this.emit('subagentPick', u.toolCallId, t.label);
          }
        }
      },
    }), stream);
    mark('acp.connect');
    const init = await this.conn.initialize({ protocolVersion: sdk.PROTOCOL_VERSION, clientCapabilities: {} });
    mark('acp.initialized');
    this.agentName = init.agentInfo?.name ?? '';
    this.imagesEnabled = !!init.agentCapabilities?.promptCapabilities?.image;
    if (resumeId) {
      const r = await this.conn.resumeSession({ sessionId: resumeId, cwd: this.cwd, mcpServers: acpMcpServers(this.cfg) });
      this.sessionId = resumeId;
      this.configOptions = r.configOptions ?? [];
    } else {
      const s = await this.conn.newSession({ cwd: this.cwd, mcpServers: acpMcpServers(this.cfg) });
      this.sessionId = s.sessionId;
      this.configOptions = s.configOptions ?? [];
    }
    mark('acp.session');
    this.emit('config', this.configOptions);
    // Booted on the vision model so image prompts are advertised; now select the user's model.
    if (boot.provider !== this.cfg.provider || boot.model !== wireModel(this.cfg.provider, this.cfg.model, this.cfg.modelVariant) || resumeId) {
      await this.applyModel(this.cfg.provider, this.cfg.model).catch((e) => this.emit('notice', `could not select ${this.cfg.model}: ${shortErr(errorText(e))}`, 'warn'));
    }
    // Always: with no effort picked, a model that can turn reasoning off is sent its own default level by name.
    await this.applyEffortOrSay(this.cfg.effort);
    // Pin the session to this mode: a resumed session otherwise keeps the sandbox it was logged with.
    if (this.bridge) await this.applyModeInPlace(this.mode);
    if (this.sessionId) noteSession(this.sessionId);
    mark('harness.ready');
  }

  /** Switch sandbox, approval policy and harness plan mode on the live session (bridge only). */
  private async applyModeInPlace(mode: ModeDef): Promise<void> {
    if (!this.bridge) throw new Error('no backend bridge');
    await this.bridge.call('set-mode', { sessionId: this.sessionId, preset: presetFor(mode, this.cfg.sandbox), plan: mode.id === 'plan', bsMode: mode.id });
    this.mode = mode;
    this.cfg.mode = mode.id;
  }

  /** Change mode: in place through the bridge, else by restarting the backend and resuming the session. */
  async setMode(mode: ModeDef): Promise<'in-place' | 'restarted'> {
    if (this.bridge?.ready && this.sessionId) {
      try { await this.applyModeInPlace(mode); return 'in-place'; } catch (e) { this.emit('notice', `in-place mode switch failed (${shortErr(errorText(e))}); restarting the backend`, 'warn'); }
    }
    await this.restart(mode);
    return 'restarted';
  }

  private onPlanReview(q: { qid: string; plan: string }): void {
    const ask = getMode('ask');
    let done = false;
    const review: PlanReview = {
      plan: q.plan,
      resolve: (approve) => {
        if (done) return;
        done = true;
        if (approve) { this.mode = ask; this.cfg.mode = ask.id; }
        this.bridge?.call('answer', { qid: q.qid, approve, ...(approve ? { preset: ask.harnessPreset } : {}) })
          .catch((e) => this.emit('notice', `plan review answer failed: ${errorText(e)}`, 'error'));
        if (approve) this.emit('mode', ask);
      },
    };
    if (this.listenerCount('plan-review') === 0) { review.resolve(false); return; }
    this.emit('plan-review', review);
  }

  /** Hide the failed turn from the model before a resend (bridge only). Returns the hidden surface seqs. */
  async dropFailedTurn(): Promise<number[] | undefined> {
    if (!this.bridge?.ready || !this.sessionId) return undefined;
    for (let i = 0; i < 20; i++) {
      const r = await this.bridge.call<{ dropped: number[]; note?: string }>('drop-failed-turn', { sessionId: this.sessionId });
      if (r.note !== 'last turn is still open') return r.dropped;
      await new Promise((res) => setTimeout(res, 100));
    }
    return undefined;
  }

  private async onPermission(req: acp.RequestPermissionRequest): Promise<acp.RequestPermissionResponse> {
    const tc = req.toolCall as { toolCallId?: string; title?: string; kind?: string; rawInput?: unknown };
    const g = this.takeGuard(tc.toolCallId);
    const choose = (id: string | undefined | null) => id ? { outcome: { outcome: 'selected' as const, optionId: id } } : { outcome: { outcome: 'cancelled' as const } };
    return choose(await this.decide(req.options, tc, g));
  }

  /** The guard finding for one tool call (by id), else the last one if it is fresh and unclaimed. */
  private takeGuard(callId?: string): (GuardInfo & { command: string; at: number }) | null {
    let g = callId ? this.guards.get(callId) ?? null : null;
    if (g) this.guards.delete(callId!);
    else if (this.lastGuard && Date.now() - this.lastGuard.at < 30_000 && !this.lastGuard.subagent && !(this.lastGuard.callId && this.guards.size && !this.lastGuardFallback && callId && this.lastGuard.callId !== callId && this.idsMatch)) g = this.lastGuard;
    if (g && callId && g.callId === callId) this.idsMatch = true;
    if (g && this.lastGuard === g) this.lastGuard = null;
    return g;
  }

  /**
   * One approval decision, from the ACP session or a subagent (through the bridge). In ASK each
   * request becomes its own PermissionAsk with its command and source; the UI queues them.
   */
  private async decide(reqOptions: acp.PermissionOption[], tc: { title?: string; kind?: string; rawInput?: unknown }, g: (GuardInfo & { command: string; at: number }) | null, source?: string): Promise<string | null> {
    const pick = (kinds: string[]) => reqOptions.find((o) => kinds.includes(o.kind))?.optionId;
    const kind = classifyAsk(tc, g);
    const decided = async (allow: boolean) => { if (kind === 'network' && g?.command) await this.bridge?.call('net', { command: g.command, allow }).catch(() => undefined); };
    const what = (g?.command || g?.path || tc.title || 'action').slice(0, 120);
    if (this.mode.permission === 'reject') {
      const label = this.mode.id === 'plan' ? 'plan mode' : 'dont-ask mode';
      this.emit('declined', { mode: this.mode.id, label, title: ASK_TITLES[kind] ?? tc.title ?? 'tool call', target: what, askKind: kind, source });
      this.emit('notice', `${label}: declined "${what}"${source ? ` (${source})` : ''}${this.mode.id === 'plan' ? ' (Shift+Tab to change mode)' : ''}`, 'warn');
      return pick(['reject_once', 'reject_always']) ?? null;
    }
    // AUTO approves ordinary asks; leaving the sandbox or reaching the network always asks the user.
    if (this.mode.permission === 'allow' && !(this.mode.id === 'auto' && (kind === 'network' || kind === 'escalation'))) {
      if (kind === 'network') await decided(true);
      return pick(['allow_once', 'allow_always']) ?? reqOptions[0]?.optionId ?? null;
    }
    let options = kind === 'network' || kind === 'escalation' ? reqOptions.filter((o) => o.kind !== 'allow_always') : reqOptions;
    // ASK-mode asks: offer "a" (allow file edits / shell commands for the rest of this session) even when the harness does not.
    const onceId = pick(['allow_once']);
    if ((kind === 'edit' || kind === 'shell' || kind === 'web') && onceId && !options.some((o) => o.kind === 'allow_always')) {
      const i = options.findIndex((o) => o.kind === 'allow_once');
      options = [...options.slice(0, i + 1), { optionId: BS_ALWAYS, name: kind === 'edit' ? 'Allow file edits for this session' : kind === 'web' ? 'Allow web search/fetch for this session' : 'Allow shell commands for this session', kind: 'allow_always' }, ...options.slice(i + 1)];
    }
    const detail = g?.command ? `$ ${g.command.slice(0, 400)}`
      : kind === 'edit' && g?.path ? `${g.tool ?? 'edit'} ${g.path}${g.preview ? `\n${g.preview}` : ''}`
      : kind === 'web' && g?.path ? `${g.tool ?? 'web'} ${g.path}`
      : tc.rawInput ? JSON.stringify(tc.rawInput).slice(0, 400) : tc.title && tc.title !== 'Permission requested' ? tc.title : undefined;
    const id = `p${++this.askSeq}`;
    return new Promise((resolve) => {
      let done = false;
      const ask: PermissionAsk = {
        id, source,
        title: ASK_TITLES[kind] ?? (tc.title && tc.title !== 'Permission requested' ? tc.title : 'Approve this tool call?'), kind: tc.kind, askKind: kind, detail, options,
        target: (g?.command || g?.path || tc.title || '').slice(0, 160) || undefined,
        resolve: (optionId: string | null) => {
          if (done) return;
          done = true;
          this.openAsks.delete(id);
          const opt = options.find((o) => o.optionId === optionId);
          const allow = !!opt && (opt.kind === 'allow_once' || opt.kind === 'allow_always');
          if (opt?.kind === 'allow_always' && (kind === 'edit' || kind === 'shell' || kind === 'web')) void this.bridge?.call('always', { category: kind }).catch(() => undefined);
          void decided(allow).then(() => resolve(optionId === BS_ALWAYS ? onceId ?? null : optionId ?? null));
        },
      };
      this.openAsks.set(id, ask);
      this.emit('permission', ask);
    });
  }

  /** A subagent's approval request, forwarded by the bridge (the ACP layer only forwards its own sessions' asks). */
  private onSubagentApproval(a: { aid: string; callId?: string; tool?: string; reason?: string; sessionId?: string; guard?: GuardInfo & { command?: string } }): void {
    const g = (a.callId ? this.takeGuard(a.callId) : null) ?? (a.guard ? { ...a.guard, command: redact(a.guard.command ?? '', Object.values(this.keys)), at: Date.now() } : null);
    const source = `subagent ${String(a.sessionId ?? '?').slice(0, 8)}`;
    this.log?.write(`[bridge] ${source} asks approval for ${a.tool ?? 'tool'}${g?.command ? `: ${g.command.slice(0, 200)}` : ''}\n`);
    const options: acp.PermissionOption[] = [{ optionId: 'allow-once', name: 'Allow once', kind: 'allow_once' }, { optionId: 'reject-once', name: 'Reject', kind: 'reject_once' }];
    this.subAsks.set(a.aid, '');
    void this.decide(options, { title: a.tool }, g, source).then((optionId) => {
      this.subAsks.delete(a.aid);
      const outcome = optionId === 'allow-once' ? 'allowed-once' : optionId ? 'rejected' : 'cancelled';
      this.log?.write(`[bridge] ${source} approval: ${outcome}\n`);
      this.bridge?.call('approval-answer', { aid: a.aid, outcome }).catch((e) => this.log?.write(`[bridge] approval answer failed: ${errorText(e)}\n`));
    });
    // Remember which PermissionAsk belongs to this bridge request so a closed request can be withdrawn.
    const last = [...this.openAsks.keys()].pop();
    if (last) this.subAsks.set(a.aid, last);
  }

  /** Withdraw a pending ask (its request was cancelled): the UI drops it from the queue. */
  private closeAsk(aid: string): void {
    const pid = this.subAsks.get(aid);
    this.subAsks.delete(aid);
    const ask = pid ? this.openAsks.get(pid) : undefined;
    if (!ask) return;
    this.emit('permission-closed', ask.id);
    ask.resolve(null);
  }

  /** Run a harness slash command such as /compact on the live session (bridge only). */
  async command(line: string): Promise<unknown> {
    if (!this.bridge?.ready || !this.sessionId) throw new Error('this needs the backend bridge');
    return this.bridge.call('command', { sessionId: this.sessionId, line }, 300_000);
  }

  /** Bridge status: guard, sandbox mask, network policy, hidden path count. */
  async bridgeStatus(): Promise<Record<string, unknown> | undefined> {
    if (!this.bridge?.ready) return undefined;
    return this.bridge.call('status');
  }

  /** Allow or block network for shell commands for the rest of this process (`/settings tool_network`). */
  async setToolNetwork(allow: boolean): Promise<void> {
    this.cfg.toolNetwork = allow;
    if (this.bridge?.ready) await this.bridge.call('tool-network', { allow });
  }

  /**
   * Send a prompt (text plus optional images) on the selected model. Images go only to a model that
   * takes them: when the selected one does not (or BS cannot confirm it), this throws ImageInputError
   * unless the caller passes `vision`, a model the user picked for this turn (TUI ask, or the
   * configured vision_model in headless runs); that switch is announced and undone after the turn.
   * On rate-limit/unavailable errors, walks the user's fallback list (image turns: only its
   * image-capable entries). Emits 'retry' before each resend so UIs can retire partial output.
   */
  async prompt(text: string, images: ImageAttachment[] = [], opts: { vision?: FallbackTarget } = {}): Promise<acp.PromptResponse> {
    if (!this.conn || !this.sessionId) throw new Error('harness not started');
    const hasOR = !!this.keys.openrouter;
    const origin: FallbackTarget = { provider: this.cfg.provider, model: this.cfg.model };
    this.attempts = [];
    this.lastUsed = undefined;
    this.steps = 0; this.repeats = 0; this.lastCallKey = ''; this.guardStop = undefined;
    this.requested = { provider: origin.provider, model: wireModel(origin.provider, origin.model, this.cfg.modelVariant) };
    if (images.length) {
      // The user attached it. Send it. Do not ask, and do not drop it.
      if (!this.imagesEnabled) await this.restart();
      return await this.send(text, images, hasOR, origin);
    }
    return this.send(text, images, hasOR, origin);
  }

  private async send(text: string, images: ImageAttachment[], hasOR: boolean, origin: FallbackTarget): Promise<acp.PromptResponse> {
    if (!this.conn || !this.sessionId) throw new Error('harness not started');
    const key = (t: FallbackTarget) => `${t.provider}:${t.model}`;
    const tried = new Set<string>([key({ provider: this.cfg.provider, model: this.cfg.model })]);
    const startProvider = this.cfg.provider;
    const chain = images.length ? fallbackChain(this.cfg, hasOR).filter((t) => imageSupport(t.provider, t.model, this.cfg) === 'yes') : fallbackChain(this.cfg, hasOR);
    const content: acp.ContentBlock[] = [{ type: 'text', text }, ...images.map((im) => ({ type: 'image' as const, mimeType: im.mimeType, data: im.data }))];
    let backoff = 0;
    let badRequests = 0;
    let dailySeen: DailyLimit | undefined;
    for (;;) {
      try {
        mark('acp.prompt');
        const res = await this.conn.prompt({ sessionId: this.sessionId, prompt: content });
        this.lastUsed = { provider: this.cfg.provider, model: wireModel(this.cfg.provider, this.cfg.model, this.cfg.modelVariant) };
        return res;
      } catch (err) {
        const msg = errorText(err);
        // A 400 is often temporary (a busy gateway, or a request refused once). Retry the same model a few times, with a
        // short wait, before the run gives up. The failed turn is dropped first, as it is before a fallback.
        if (errorCode(msg) === 'BAD_REQUEST' && badRequests < 3) {
          badRequests++;
          const wait = 1000 * 2 ** (badRequests - 1);
          this.emit('notice', `${this.cfg.model} answered 400 (${shortErr(readableError(msg))}); retrying in ${wait / 1000}s (${badRequests}/3)`, 'warn');
          await this.dropFailedTurn().catch(() => undefined);
          await new Promise((r) => setTimeout(r, wait));
          continue;
        }
        const daily = this.cfg.provider === 'openrouter' ? dailyFreeLimit(msg) : undefined;
        this.attempts.push({ provider: this.cfg.provider, model: wireModel(this.cfg.provider, this.cfg.model, this.cfg.modelVariant), error: shortErr(msg), code: errorCode(msg) });
        dailySeen = daily ?? dailySeen;
        // The daily free cap is account-wide: every openrouter :free target would fail the same way.
        const usable = (t: FallbackTarget) => !tried.has(key(t)) && !(dailySeen && t.provider === 'openrouter' && t.model.endsWith(':free')) && (t.provider === startProvider || !!this.keys[t.provider] || !providerNeedsKey(t.provider, this.cfg));
        const next = isRateLimitOrUnavailable(msg) ? chain.find(usable) : undefined;
        if (!next) {
          await this.restoreModel(origin, 'the fallback chain failed');
          let readable = readableError(msg);
          if (dailySeen && !daily) readable += ` (the :free models were skipped: ${dailyLimitMessage(dailySeen).split('. ')[0]})`;
          // Several models tried: say what each one answered, not just the last.
          if (this.attempts.length > 1) readable = `all ${this.attempts.length} models failed: ${this.attempts.map((a) => `${formatTarget(a, startProvider)} (${clip(a.error.replace(/ \(Mock…$/, ''), 70)})`).join('; ')}${dailySeen && !daily ? ` (the :free models were skipped: ${dailyLimitMessage(dailySeen).split('. ')[0]})` : ''}`;
          // The failed turn would stay in the context of every later prompt on this backend, and each would fail the same way.
          // Drop it, so the next prompt starts clean. The transcript keeps the error.
          await this.dropFailedTurn().catch(() => undefined);
          const out = readable === msg ? (err instanceof Error ? err : new Error(msg)) : Object.assign(new Error(readable), { cause: err });
          throw Object.assign(out, { code: this.attempts.length > 1 ? 'ALL_MODELS_FAILED' : errorCode(msg), attempts: [...this.attempts] });
        }
        tried.add(key(next));
        const label = formatTarget(next, startProvider);
        const wait = daily ? 0 : Math.min(1000 * 2 ** backoff++, 8000);
        const why = daily ? 'OpenRouter daily free-model limit reached' : shortErr(readableError(msg));
        this.emit('notice', `${this.cfg.model} unavailable (${why}); falling back to ${label}${wait ? ` in ${Math.round(wait / 1000)}s` : ''}`, 'warn');
        // Clean context: hide the failed turn (prompt, partial steps, tool results) so the
        // next model sees the prompt exactly once when it is sent again below.
        const dropped = await this.dropFailedTurn().catch((e) => { this.emit('notice', `could not drop the failed turn (${shortErr(errorText(e))}); the retry keeps it in context`, 'warn'); return undefined; });
        if (process.env.BS_DEBUG_ACP) this.log?.write(`[bridge] drop scheduled for the retry ${JSON.stringify(dropped)}\n`);
        if (wait) await new Promise((r) => setTimeout(r, wait));
        const failed = this.cfg.model;
        await this.applyModel(next.provider, next.model);
        this.emit('retry', { failed, next: label, reason: why, cleanContext: dropped !== undefined });
      }
    }
  }

  /** Put the user's selected model back (after a failed fallback chain or a one-turn vision switch). */
  private async restoreModel(origin: FallbackTarget, why: string): Promise<void> {
    if (this.cfg.provider === origin.provider && this.cfg.model === origin.model) return;
    try {
      await this.applyModel(origin.provider, origin.model);
      this.emit('notice', `${why}; back on ${formatTarget(origin, 'openrouter')}`, 'info');
    } catch (e) { this.emit('notice', `could not switch back to ${origin.model}: ${shortErr(errorText(e))}`, 'warn'); }
  }

  /** Runaway guard: too many tool calls in one turn, or one identical call over and over, cancels the turn. */
  private steps = 0;
  private lastCallKey = '';
  private repeats = 0;
  guardStop?: { code: 'MAX_STEPS' | 'REPEATED_TOOL_CALL'; message: string };
  private guardStep(u: { title?: string; rawInput?: unknown }): void {
    this.steps++;
    const k = JSON.stringify([u.title ?? '', u.rawInput ?? null]);
    this.repeats = k === this.lastCallKey ? this.repeats + 1 : 1;
    this.lastCallKey = k;
    if (this.guardStop) return;
    const max = this.cfg.maxSteps ?? 0, rep = this.cfg.maxRepeatToolCalls ?? 0;
    if (max > 0 && this.steps > max) this.guardStop = { code: 'MAX_STEPS', message: `stopped the turn after ${max} tool calls (max_steps; \`config set max_steps <n>\`, 0 = no limit)` };
    else if (rep > 0 && this.repeats >= rep) this.guardStop = { code: 'REPEATED_TOOL_CALL', message: `stopped the turn: the model made the same ${u.title ?? 'tool'} call ${this.repeats} times in a row (max_repeat_tool_calls; 0 = off)` };
    if (this.guardStop) { this.emit('notice', this.guardStop.message, 'warn'); void this.cancel(); }
  }

  async cancel(): Promise<void> {
    if (this.conn && this.sessionId) await this.conn.cancel({ sessionId: this.sessionId }).catch(() => undefined);
  }

  private optionId(kind: 'model' | 'effort'): string | undefined {
    const o = this.configOptions.find((c) => kind === 'model' ? (c.category === 'model' || c.id === 'model') : (c.category === 'thought_level' || /effort|reason/i.test(c.id)));
    return o?.id;
  }

  /** From the UI: a pending restart (e.g. /subagent-effort right before) would resume over an in-place switch, so wait for it. */
  async setModel(provider: ProviderId, model: string): Promise<void> {
    await this.restartQueue;
    return this.applyModel(provider, model);
  }
  private async applyModel(provider: ProviderId, model: string): Promise<void> {
    if (!this.conn || !this.sessionId) return;
    // The backend only knows the models it was started with. A new pick (e.g. a paid model with the
    // routing variant in force, shown as model:nitro) needs a restart that registers it; the session
    // resumes. If that fails, the old model is restored and the error is thrown.
    if (this.registered.size && !this.registered.has(modelKey(provider, wireModel(provider, model, this.cfg.modelVariant)))) {
      const prev = { provider: this.cfg.provider, model: this.cfg.model };
      this.cfg.provider = provider; this.cfg.model = model;
      await this.restart(undefined, { revert: () => { this.cfg.provider = prev.provider; this.cfg.model = prev.model; } });
      return;
    }
    const id = this.optionId('model') ?? 'model';
    const value = JSON.stringify([harnessProvider(provider), wireModel(provider, model, this.cfg.modelVariant)]);
    let r: { configOptions?: acp.SessionConfigOption[] };
    try {
      r = await this.conn.setSessionConfigOption({ sessionId: this.sessionId, configId: id, value } as acp.SetSessionConfigOptionRequest);
    } catch (e) {
      // The running process was started before this route existed. Restart registers it.
      if (!/unknown model option/i.test(errorText(e))) throw e;
      const prev = { provider: this.cfg.provider, model: this.cfg.model };
      this.cfg.provider = provider; this.cfg.model = model;
      await this.restart(undefined, { revert: () => { this.cfg.provider = prev.provider; this.cfg.model = prev.model; } });
      return;
    }
    this.noteSessionModel(provider, wireModel(provider, model, this.cfg.modelVariant));
    this.cfg.provider = provider;
    this.cfg.model = model;
    this.configOptions = r.configOptions ?? this.configOptions;
    this.emit('config', this.configOptions);
    // The new model takes its own levels: re-apply the requested effort (or its default) for it.
    if (this.optionId('effort') || this.cfg.effort) await this.applyEffortOrSay(this.cfg.effort);
  }

  /** What the selected model really takes for reasoning (OpenRouter's metadata, or your declaration). */
  reasoningSpec(): ReasoningSpec { return reasoningFor(this.cfg.provider, this.cfg.model, this.cfg); }

  /** From the UI: only a level this model lists; anything else throws with the levels it does take. */
  async setEffort(effort: string): Promise<void> {
    await this.restartQueue;
    const e = resolveEffort(effort);
    const r = resolveLevel(this.reasoningSpec(), e);
    if ('error' in r) throw new Error(`reasoning effort ${e} not available: ${this.cfg.model} ${r.error}`);
    await this.selectLevel(r.level);
    this.cfg.effort = e;
  }
  /** Select a level in the session ('' = send none). */
  private async selectLevel(level: string): Promise<void> {
    if (!this.conn || !this.sessionId) return;
    const id = this.optionId('effort');
    if (!id) { if (level) throw new Error(`${this.cfg.model} has no reasoning-effort setting in this session`); return; }
    const choices = this.effortChoices();
    if (!choices.includes(level)) throw new Error(`the session offers ${choices.map((c) => c || 'default').join(' | ')} for ${this.cfg.model}, not ${level || 'default'}`);
    if ((this.currentEffortValue() ?? '') === level) return;
    const r = await this.conn.setSessionConfigOption({ sessionId: this.sessionId, configId: id, value: level } as acp.SetSessionConfigOptionRequest);
    this.configOptions = r.configOptions ?? this.configOptions;
    this.emit('config', this.configOptions);
  }

  /**
   * Apply the requested effort ('' = the model's default) at start and after a model switch. A level the
   * model does not list is not sent, with a notice naming the levels it does take.
   */
  async applyEffortOrSay(effort: string): Promise<boolean> {
    const e = resolveEffort(effort ?? '');
    const spec = this.reasoningSpec();
    // Called on (re)start, after a /model switch too: name the model now selected, not the one the last turn used.
    const model = this.cfg.model;
    const r = resolveLevel(spec, e);
    if ('error' in r) {
      this.emit('notice', `reasoning effort ${e} ignored: ${model} ${r.error}; sending ${spec.defaultLevel ? `its default ${spec.defaultLevel}` : 'no effort'}`, 'warn');
      await this.selectLevel(spec.defaultLevel).catch(() => undefined);
      return false;
    }
    try { await this.selectLevel(r.level); return true; } catch (err) {
      this.emit('notice', `reasoning effort ${r.level || 'default'} not applied on ${model}: ${shortErr(errorText(err))}; sending without it`, 'warn');
      await this.selectLevel('').catch(() => undefined);
      return false;
    }
  }

  private currentEffortValue(): string | undefined {
    const id = this.optionId('effort');
    const o = this.configOptions.find((c) => c.id === id) as { currentValue?: unknown } | undefined;
    return typeof o?.currentValue === 'string' ? o.currentValue : undefined;
  }
  /** The effort the next request carries ('' = no reasoning effort is sent). Shown in the footer instead of the requested one. */
  sentEffort(): string {
    if (!this.optionId('effort')) return '';
    const v = this.currentEffortValue() ?? '';
    if (v) return v;
    const w = this.reasoningSpec().wire;
    return w && w.off ? 'off' : '';
  }
  /** Picker hint for the "default" row: what it sends. */
  defaultEffortHint(): string {
    const s = this.reasoningSpec();
    return s.defaultLevel ? `sends ${s.defaultLevel}, the model's default` : 'sends no effort; the model decides';
  }
  /** Why the model has no effort picker (for the notice). */
  reasoningNote(): string { return describeSpec(this.reasoningSpec()); }

  /** Values the harness currently advertises for the effort selector. */
  effortChoices(): string[] {
    const id = this.optionId('effort');
    const o = this.configOptions.find((c) => c.id === id) as { options?: { value: string }[] } | undefined;
    return o?.options?.map((x) => x.value) ?? [];
  }

  /** Mode changes need a fresh harness process (sandbox + approval are process-level); the session resumes. */
  /** Remember a model the live session ran on (it must stay registered for a resume). */
  private noteSessionModel(provider: string, model: string): void {
    if (!this.sessionTargets.some((t) => t.provider === provider && t.model === model)) this.sessionTargets.push({ provider, model });
  }
  private sessionTargets: { provider: string; model: string }[] = [];

  /**
   * Restart the backend and resume the session. Never leaves the session dead: when the resume
   * fails, a model the session used but BS no longer registers is added and the resume retried;
   * then `revert` (the caller's old settings) is applied and retried; last, a new session starts.
   * Each recovery is reported in the thrown error (the backend is up again when it throws).
   */
  async restart(mode?: ModeDef, opts: { fresh?: boolean; revert?: () => void } = {}): Promise<void> {
    // Restarts run one at a time: two quick setting changes (e.g. /subagents then /subagent-effort)
    // used to stop the backend while the first restart was still connecting ("ACP connection closed").
    const run = async () => {
      if (mode) { this.mode = mode; this.cfg.mode = mode.id; }
      const resume = opts.fresh ? undefined : this.sessionId;
      const attempt = async (id?: string) => { await this.stop(); await this.start(id); };
      let first: unknown;
      try { return await attempt(resume); } catch (e) { first = e; }
      if (!resume) throw first;
      const missing = /provider "([^"]+)" has no configured model "([^"]+)"/.exec(errorText(first));
      if (missing) {
        this.noteSessionModel(missing[1], missing[2]);
        this.log?.write(`[restart] resume needs ${missing[1]}:${missing[2]}; registering it and retrying\n`);
        try { return await attempt(resume); } catch { /* fall through */ }
      }
      if (opts.revert) {
        opts.revert();
        try { await attempt(resume); throw new RestartRecovered(`${shortErr(errorText(first))}; the change was reverted and the session resumed`, 'reverted'); }
        catch (e) { if (e instanceof RestartRecovered) throw e; }
      }
      const dead = resume;
      this.sessionId = undefined;
      try { await attempt(undefined); }
      catch (e) { await this.stop().catch(() => undefined); throw new Error(`${shortErr(errorText(first))}; recovery failed too: ${shortErr(errorText(e))}`); }
      throw new RestartRecovered(`${shortErr(errorText(first))}; session ${dead.slice(0, 8)} could not be resumed, so a new session started (/resume ${dead.slice(0, 8)} to try it again)`, 'new-session');
    };
    // A restart asked for while the first start is still connecting waits for it: stopping mid-connect
    // killed the boot ("could not start the agent backend: … reading 'newSession'") and lost the change.
    const after = () => (this.booting ? this.booting.then(() => undefined, () => undefined) : undefined);
    const p = this.restartQueue.then(after).then(run, run);
    this.restartQueue = p.catch(() => undefined);
    return p;
  }
  private restartQueue: Promise<void> = Promise.resolve();
  private booting?: Promise<void>;
  /** The first start of this harness; restarts asked for meanwhile queue behind it. */
  boot(resumeId?: string): Promise<void> {
    if (!this.booting) this.booting = this.start(resumeId);
    return this.booting;
  }

  async stop(): Promise<void> {
    this.stopping = true;
    this.booting = undefined;
    const child = this.child;
    this.child = undefined;
    this.conn = undefined;
    this.bridge = undefined;
    if (child && child.exitCode === null) {
      if (this.sessionId) {
        // Best effort: let the harness flush the session before we close stdin.
      }
      // Close stdin first and give the harness a moment to flush the session log (a SIGTERM right
      // away can lose the last turn/end record), then SIGTERM, then SIGKILL.
      child.stdin?.end();
      await new Promise<void>((resolve) => {
        let t2: ReturnType<typeof setTimeout> | undefined;
        const t1 = setTimeout(() => { child.kill('SIGTERM'); t2 = setTimeout(() => { child.kill('SIGKILL'); resolve(); }, 3000); }, 1500);
        child.once('exit', () => { clearTimeout(t1); if (t2) clearTimeout(t2); resolve(); });
      });
    }
    clearInterval(this.kvSweep);
    this.kvSweep = undefined;
    this.log?.end();
  }
}

/** A restart failed but BS recovered (reverted the change, or opened a new session): the backend is up. */
export class RestartRecovered extends Error {
  constructor(message: string, public how: 'reverted' | 'new-session') { super(message); }
}

export function errorText(err: unknown): string {
  if (err instanceof Error) {
    // ACP errors carry the harness's real reason in data.details ("Internal error" alone says nothing).
    const details = (err as { data?: { details?: unknown } }).data?.details;
    return typeof details === 'string' && details ? `${err.message}: ${details}` : err.message;
  }
  if (err && typeof err === 'object') {
    const e = err as { message?: string; data?: unknown };
    return [e.message, e.data ? JSON.stringify(e.data) : ''].filter(Boolean).join(' ');
  }
  return String(err);
}
function shortErr(s: string): string { return clip(readableError(s), 120); }

/** A machine-readable code for a model error (JSON output). */
export function errorCode(msg: string): string {
  if (dailyFreeLimit(msg)) return 'DAILY_FREE_LIMIT';
  const m = /(?:^|\b)(?:HTTP |Internal error: |turn failed: )*(\d{3})\b/.exec(msg.trim());
  const st = m ? Number(m[1]) : 0;
  if (st === 402 || /insufficient credits|requires more credits|payment required/i.test(msg)) return 'PAYMENT_REQUIRED';
  if (st === 429 || /rate.?limit/i.test(msg)) return 'RATE_LIMITED';
  if (st === 401 || st === 403) return 'AUTH_FAILED';
  if (st === 400) return 'BAD_REQUEST';
  if (st === 404 || /no endpoints found|not a valid model/i.test(msg)) return 'MODEL_NOT_FOUND';
  if (st >= 500) return 'PROVIDER_ERROR';
  return 'MODEL_ERROR';
}

export function harnessInstalled(): boolean { try { return existsSync(dshBin()); } catch { return false; } }

/** Headless line for a failed tool: its name and the reason; nothing for a plain non-zero exit (the model sees that). */
export function toolFailLine(title: string, content: unknown): string {
  const text = (Array.isArray(content) ? content : []).map((c: any) => c?.content?.text ?? c?.text ?? '').join(' ').replace(/\s+/g, ' ').trim();
  if (/^(\(no output\) )?\[exit code: \d+\]$/.test(text) || /aborted before dispatch|resolve aborted|^cancell?ed$/i.test(text)) return '';
  const why = text.replace(/^Error:\s*/, '');
  return `✗ ${title} failed${why ? `: ${why.length > 160 ? why.slice(0, 159) + '…' : why}` : ''}`;
}
