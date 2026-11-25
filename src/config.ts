import { chmodSync, existsSync, mkdirSync, readFileSync, writeFileSync, renameSync } from 'node:fs';
import { homedir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { preset, bsKeyEnv } from './providers.js';
import { resolveModeId, resolveSandbox, resolveEffort } from './modes.js';
import { COMMAND } from './brand.js';

/** Every BS path hangs off BS_HOME (default ~/.bs). */
export function bsHome(): string {
  return process.env.BS_HOME || join(homedir(), '.bs');
}
export const paths = {
  get home() { return bsHome(); },
  get config() { return join(bsHome(), 'config.json'); },
  get keys() { return join(bsHome(), 'keys.json'); },
  get harnessHome() { return join(bsHome(), 'harness'); },
  get patch() { return join(bsHome(), 'harness', 'bs.patch.yml'); },
  get logs() { return join(bsHome(), 'logs'); },
  get userSkills() { return join(bsHome(), 'skills'); },
  get cache() { return join(bsHome(), 'cache'); },
  /** KV-cache slot files the model server writes (llama.cpp --slot-save-path); BS deletes them past kv_cache_ttl. */
  get kvCache() { return join(bsHome(), 'kv-cache'); },
  get updateCheck() { return join(bsHome(), 'cache', 'update-check.json'); },
  /** V8 code cache for BS and the harness (hidden from tools like the keys; see bs-bridge hiddenPaths). */
  get compileCache() { return join(bsHome(), 'cache', 'v8'); },
};

/** 'openrouter' (built in) or the name of an extra provider in `providers`. */
export type ProviderId = string;

/** An extra OpenAI-compatible endpoint. */
export interface ProviderConfig {
  baseURL: string;
  models: string[];
  /** Tried in order on 429/unavailable before the OpenRouter free chain. */
  fallbackModels?: string[];
  /** Models that accept image input. */
  vision?: string[];
  /** Models declared to take a reasoning effort (sent as OpenAI-style reasoning_effort). Undeclared models get none. */
  reasoning?: string[];
  /** Per declared model, the effort levels it takes (default: minimal, low, medium, high). */
  reasoningLevels?: Record<string, string[]>;
  /** Preset it was created from (openai, groq, together, deepseek, ollama, lmstudio). */
  preset?: string;
  /** Local servers that need no key. */
  noKey?: boolean;
  /** Env var the user named for this provider's key (`providers add --key-env NAME`); checked after BS_<NAME>_API_KEY. */
  keyEnv?: string;
  /** Harness route protocol. Unset means OpenAI-compatible. */
  api?: string;
  /** Generic request headers passed verbatim to the harness provider (e.g. optional capability hints). BS never interprets them. */
  headers?: Record<string, string>;
  /** Use the harness app's own route and model catalogue. No base URL override. */
  native?: boolean;
}

export interface BsConfig {
  /** Transient (never saved): extra models a live session used, registered on restart so it can resume. */
  sessionTargets?: { provider: string; model: string }[];
  provider: ProviderId;
  model: string;
  mode: string;
  effort: string;
  /**
   * Models tried in order when the selected one is rate limited (429) or unavailable. Entries are
   * `model` (same provider) or `provider:model`. Unset = the default: DEFAULT_FREE_CHAIN when the
   * selected model is an OpenRouter :free model, else no fallback. [] = never fall back.
   */
  fallbackModels?: string[];
  /**
   * Vision model the user picked for image prompts when the selected model has no image input.
   * Unset = none: BS never reroutes an image on its own (the TUI asks, headless runs fail).
   */
  visionModel?: string;
  /** OpenRouter routing variant for non-:free models: '' | nitro | floor | exacto. */
  modelVariant: string;
  /** Which model subagents run on: inherit the parent's exact request config, one fixed target, or notes-based options. */
  subagentModel: SubagentModelConfig;
  /** Which reasoning effort subagents run with: inherit, one fixed effort, or notes-based options. */
  subagentEffort: SubagentEffortConfig;
  /** Extra OpenAI-compatible providers by name. */
  providers: Record<string, ProviderConfig>;
  /** Extra models to expose on OpenRouter beyond the curated list. */
  openrouterModels: string[];
  /** Also load the shared ~/.agents/skills and project .agents/skills folders (off by default). */
  agentsSkills: boolean;
  /** Stop a turn after this many tool calls (0 = no limit). */
  maxSteps: number;
  /** Stop a turn when the same tool call (same tool, same arguments) repeats this many times in a row (0 = off). */
  maxRepeatToolCalls: number;
  /** Most subagents running at once in one session (the harness default is 8; more are refused, not queued). */
  maxSubagents: number;
  /** Most agents running at once counting the main one (0 = off). Caps live children at maxAgents - 1
   *  on top of maxSubagents; 1 disables the delegation tools so only the main agent runs. */
  maxAgents: number;
  /** Hours a saved KV-cache slot file may sit in ~/.bs/kv-cache before it is deleted (0 = keep forever).
   *  The model server writes the files (llama.cpp --slot-save-path); BS owns only the expiry. */
  kvCacheTtl: number;
  /** Compact the conversation when it fills this percent of the context window (0 = the backend's own
   *  threshold). A lower value compacts sooner — on a local model, while the prefix is still warm. */
  compactThreshold: number;
  /** Daily background check for a newer release (TUI only). */
  updateCheck: boolean;
  updateChannel: 'stable' | 'beta';
  /** Harness execution mode: stock PTC (one run_code tool, fork delegation) or the standard native executor. */
  harnessMode: 'ptc' | 'standard';
  /** Agent teamwork on by default for new sessions (stock agent-team defaultEnabled). Per-session toggle still wins. */
  team: boolean;
  /** Web search/fetch tools (off by default: they contact arbitrary hosts). */
  /** Unset: on for OpenRouter models, off for the rest (webToolsWanted in harness.ts). An explicit value always wins. */
  webTools?: boolean;
  /** Model OpenRouter runs the web_search/web_fetch server tools with ('' = your model on OpenRouter, else the default free model). */
  webModel: string;
  /** Sandbox profile override: '' follows the permission mode; workspace | read-only | strict | off. */
  sandbox: string;
  /** Network for tool subprocesses (shell commands). Off by default; ask mode can approve one command at a time. */
  toolNetwork: boolean;
  /** MCP servers handed to every session (stdio or http). */
  mcpServers: Record<string, McpServerConfig>;
  /** Tool rules: patterns like `Bash(git status)`, `Bash(npm:*)`, `Write`, `Read(./src/**)`. */
  permissions: { allow: string[]; deny: string[] };
  /** Extra instructions appended to the system prompt. */
  rules: string;
  /** Show the model's thinking blocks in the TUI. */
  showThinking: boolean;
  /** Offer "always allow" on approval prompts. */
  rememberToolApprovals: boolean;
  /** Plan mode available (/plan, Shift+Tab). Reference setting `plan_mode`. */
  planMode: boolean;
  /** Tip line on the welcome screen. Reference setting `show_tips`. */
  showTips: boolean;
  /** Which row approval prompts preselect: allow or deny. Reference setting `default_selected_permission`. */
  defaultSelectedPermission: 'allow' | 'deny';
  /** A first-key y / a / n in an approval dialog answers only after this many ms with no further printable key
   *  (more keys make it typed text). 0 = answer at once. Reference setting `approval_key_window_ms`. */
  approvalKeyWindowMs: number;
}

export type SubagentSetup = 'inherit' | 'fixed' | 'options';
/** One named subagent choice with the user's note on when to use it. */
export interface SubagentModelOption { name: string; model: string; note: string }
export interface SubagentEffortOption { name: string; effort: string; note: string }
export interface SubagentModelConfig { mode: SubagentSetup; model?: string; options?: SubagentModelOption[] }
export interface SubagentEffortConfig { mode: SubagentSetup; effort?: string; options?: SubagentEffortOption[] }

/** OpenRouter routing variants (suffixes accepted on any model id; see openrouter.ai/docs model variants). */
export const ROUTING_VARIANTS = ['nitro', 'floor', 'exacto'] as const;
export const REASONING_EFFORTS = ['off', 'minimal', 'low', 'medium', 'high', 'xhigh', 'max'];

/** The free chain, used as the fallback default only while the selected model is an OpenRouter :free model. */
export const DEFAULT_FREE_CHAIN = [
  'poolside/laguna-s-2.1:free',
  'recursive/flint-v1.0:free',
  'nvidia/nemotron-3-ultra-550b-a55b:free',
  'nvidia/nemotron-3.5-super-vl:free',
  'google/gemma-4-31b-it:free',
  'poolside/laguna-xs-2.1:free',
];
/** Values v0.2.7 and older wrote into every config.json as defaults (not user choices). */
const OLD_DEFAULT_VISION = 'nvidia/nemotron-3.5-super-vl:free';

export interface McpServerConfig {
  type?: 'stdio' | 'http';
  command?: string;
  args?: string[];
  env?: Record<string, string>;
  url?: string;
  headers?: Record<string, string>;
  enabled?: boolean;
}

export const DEFAULT_CONFIG: BsConfig = {
  provider: 'openrouter',
  model: 'poolside/laguna-s-2.1:free',
  mode: 'ask',
  effort: '',
  modelVariant: '',
  subagentModel: { mode: 'inherit' },
  subagentEffort: { mode: 'inherit' },
  providers: {},
  openrouterModels: [],
  agentsSkills: false,
  maxSteps: 0,
  maxRepeatToolCalls: 0,
  maxSubagents: 40,
  maxAgents: 0,
  kvCacheTtl: 12,
  compactThreshold: 0,
  harnessMode: 'ptc',
  team: true,
  updateCheck: true,
  updateChannel: 'stable',
  webModel: '',
  sandbox: '',
  toolNetwork: false,
  mcpServers: {},
  permissions: { allow: [], deny: [] },
  rules: '',
  showThinking: true,
  rememberToolApprovals: true,
  planMode: true,
  showTips: false,
  defaultSelectedPermission: 'allow',
  approvalKeyWindowMs: 250,
};

export type Keys = Record<string, string>;

export function ensureHome(): void {
  for (const dir of [paths.home, paths.harnessHome, paths.logs, paths.userSkills, paths.cache, paths.kvCache]) {
    if (!existsSync(dir)) mkdirSync(dir, { recursive: true, mode: 0o700 });
    try { chmodSync(dir, 0o700); } catch { /* best effort */ }
  }
}

function readJson<T>(file: string, fallback: T): T {
  try { return JSON.parse(readFileSync(file, 'utf8')) as T; } catch { return fallback; }
}

/** Atomic write with explicit permissions (0600 for anything that can hold a secret). */
export function writeJson(file: string, value: unknown, mode = 0o600): void {
  ensureHome();
  // Shared files live outside BS_HOME (~/.dsh); that folder is absent until the harness app runs.
  mkdirSync(dirname(file), { recursive: true, mode: 0o700 });
  const tmp = `${file}.${process.pid}.tmp`;
  writeFileSync(tmp, JSON.stringify(value, null, 2) + '\n', { mode });
  chmodSync(tmp, mode);
  renameSync(tmp, file);
  chmodSync(file, mode);
}

/** Old config shapes: `provider: deepseek` (direct API) and a single `custom` endpoint. */
export function migrateConfig(raw: Record<string, any>): Partial<BsConfig> {
  const out: Record<string, any> = { ...raw };
  const providers: Record<string, ProviderConfig> = { ...(raw.providers ?? {}) };
  if (raw.custom && typeof raw.custom === 'object') {
    if (raw.custom.baseURL && !providers.custom) providers.custom = { baseURL: raw.custom.baseURL, models: raw.custom.models ?? [], ...(raw.custom.fallbackModels?.length ? { fallbackModels: raw.custom.fallbackModels } : {}) };
    delete out.custom;
  }
  if (raw.provider === 'deepseek' && !providers.deepseek) {
    // DeepSeek now runs through OpenRouter; no DeepSeek account or key is needed.
    out.provider = 'openrouter';
    out.model = raw.model && !String(raw.model).includes('/') ? `deepseek/${raw.model}` : raw.model;
  }
  out.providers = providers;
  // v0.2.7 and older saved the default chain and vision model into every config: those were never user choices.
  if (Array.isArray(raw.fallbackModels) && raw.fallbackModels.length > 0 && JSON.stringify(raw.fallbackModels) === JSON.stringify(DEFAULT_FREE_CHAIN)) delete out.fallbackModels;
  if (raw.visionModel === OLD_DEFAULT_VISION || raw.visionModel === '') delete out.visionModel;
  if (typeof raw.mode === 'string') out.mode = resolveModeId(raw.mode) ?? 'ask';
  return out;
}

/** B33: `provider:model` names its provider when the prefix is openrouter or a configured provider (OpenRouter ids like vendor/model:free never match). */
export function splitModelRef(ref: string, cfg: Pick<BsConfig, 'providers'>): { provider?: ProviderId; model: string } {
  const i = ref.indexOf(':');
  if (i > 0) { const p = ref.slice(0, i); if (!p.includes('/') && (p === 'openrouter' || cfg.providers[p])) return { provider: p, model: ref.slice(i + 1) }; }
  return { model: ref };
}
/** A model saved or exported as `provider:model` selects that provider (as /model and -m do), so the prefix is never sent as part of the id. */
function normalizeModelRef(cfg: BsConfig): BsConfig {
  const t = splitModelRef(cfg.model ?? '', cfg);
  if (t.provider && t.model) { cfg.provider = t.provider; cfg.model = t.model; }
  return cfg;
}

export function loadConfig(): BsConfig {
  const raw = migrateConfig(readJson<Record<string, any>>(paths.config, {}));
  return normalizeModelRef({
    ...DEFAULT_CONFIG,
    ...raw,
    providers: { ...(raw.providers ?? {}) },
    mcpServers: { ...(raw.mcpServers ?? {}) },
    permissions: { allow: [...(raw.permissions?.allow ?? [])], deny: [...(raw.permissions?.deny ?? [])] },
    subagentModel: { ...DEFAULT_CONFIG.subagentModel, ...(raw.subagentModel ?? {}) },
    subagentEffort: { ...DEFAULT_CONFIG.subagentEffort, ...(raw.subagentEffort ?? {}) },
    // Clamp hand-edited values: anything other than 'standard' keeps the stock PTC default.
    harnessMode: raw.harnessMode === 'standard' ? 'standard' : 'ptc',
    team: raw.team !== false,
  } as BsConfig);
}

// ---------- project config ----------
/** Settings a project may set in <project>/.bs/config.json (they override the user's for that project). */
/** Which provider serves a vision model id: an explicit `provider:` prefix, a BYO provider that lists it, else OpenRouter for `vendor/model` ids, else the current provider. */
export function visionHome(id: string, cfg: BsConfig): { provider: ProviderId; model: string } {
  const i = id.indexOf(':');
  if (i > 0) { const p = id.slice(0, i); if (!p.includes('/') && (p === 'openrouter' || cfg.providers[p])) return { provider: p, model: id.slice(i + 1) }; }
  for (const [name, pr] of Object.entries(cfg.providers)) if (pr.models.includes(id) || pr.vision?.includes(id)) return { provider: name, model: id };
  return { provider: id.includes('/') ? 'openrouter' : cfg.provider, model: id };
}
/** vision_model is stored with its provider (`provider:model`) so a later provider switch cannot pair it with the wrong one. */
function qualifyVision(v: string, cfg: BsConfig): string {
  const i = v.indexOf(':');
  if (i > 0 && !v.slice(0, i).includes('/') && v.slice(0, i) !== 'openrouter' && !cfg.providers[v.slice(0, i)]) throw new Error(`vision_model: no provider named ${v.slice(0, i)} (\`providers list\`)`);
  const t = visionHome(v, cfg);
  return `${t.provider}:${t.model}`;
}

export const PROJECT_FIELDS = ['fallbackModels', 'modelVariant', 'subagentModel', 'subagentEffort', 'visionModel', 'maxAgents'] as const;
export type ProjectConfig = Partial<Pick<BsConfig, typeof PROJECT_FIELDS[number]>>;

/** <dir>/.bs/config.json for the nearest dir at or above cwd (stops at the repo root; never the user's BS home). */
export function findProjectConfig(cwd: string): string | undefined {
  const home = resolve(homedir());
  const user = resolve(paths.config);
  let dir = resolve(cwd);
  for (;;) {
    const f = join(dir, '.bs', 'config.json');
    if (dir !== home && resolve(f) !== user && existsSync(f)) return f;
    if (existsSync(join(dir, '.git')) || dir === home) return undefined;
    const up = resolve(dir, '..');
    if (up === dir) return undefined;
    dir = up;
  }
}
/** Where `config set --project` writes: an existing project file, else <git root or cwd>/.bs/config.json. */
export function projectConfigTarget(cwd: string): string {
  const found = findProjectConfig(cwd);
  if (found) return found;
  let dir = resolve(cwd);
  for (;;) {
    if (existsSync(join(dir, '.git'))) return join(dir, '.bs', 'config.json');
    const up = resolve(dir, '..');
    if (up === dir) return join(resolve(cwd), '.bs', 'config.json');
    dir = up;
  }
}
/** A hand-edited project file is checked field by field; a bad field is ignored, never half-applied. */
function validProjectValue(k: typeof PROJECT_FIELDS[number], v: any): boolean {
  const str = (x: unknown) => typeof x === 'string' && x.length > 0 && x.length < 300 && !/\s/.test(x);
  try {
    switch (k) {
      case 'fallbackModels': return Array.isArray(v) && v.length <= 20 && v.every(str);
      case 'visionModel': return str(v);
      case 'modelVariant': return typeof v === 'string' && parseVariant(v) === v;
      case 'subagentModel': return v && ['inherit', 'fixed', 'options'].includes(v.mode) && (v.mode !== 'fixed' || str(v.model)) && (v.options === undefined || (Array.isArray(v.options) && v.options.every((o: any) => o && NAME_RE.test(String(o.name)) && str(o.model) && typeof o.note === 'string' && o.note)));
      case 'subagentEffort': return v && ['inherit', 'fixed', 'options'].includes(v.mode) && (v.mode !== 'fixed' || REASONING_EFFORTS.includes(v.effort)) && (v.options === undefined || (Array.isArray(v.options) && v.options.every((o: any) => o && NAME_RE.test(String(o.name)) && REASONING_EFFORTS.includes(o.effort) && typeof o.note === 'string' && o.note)));
      case 'maxAgents': return Number.isInteger(v) && v >= 0 && v <= 999999;
    }
  } catch { return false; }
  return false;
}
export function loadProjectConfig(cwd: string): { file?: string; values: ProjectConfig; problems: string[] } {
  const file = findProjectConfig(cwd);
  if (!file) return { values: {}, problems: [] };
  const problems: string[] = [];
  let raw: Record<string, any> = {};
  try {
    const j = JSON.parse(readFileSync(file, 'utf8'));
    if (j && typeof j === 'object' && !Array.isArray(j)) raw = j;
    else problems.push(`${file} is not a JSON object; ignored`);
  } catch (e) { problems.push(`${file} is not valid JSON (${(e as Error).message}); ignored`); }
  const values: Record<string, unknown> = {};
  const allowed = PROJECT_FIELDS.map((f) => SETTINGS.find((d) => d.field === f && d.project)?.key ?? f);
  for (const [key, v] of Object.entries(raw)) {
    // Keys are the config fields (subagentModel) or the setting names (subagent_model).
    const field = (PROJECT_FIELDS as readonly string[]).includes(key) ? key as typeof PROJECT_FIELDS[number] : SETTINGS.find((d) => d.project && (d.key === key || d.aliases?.includes(key)) && (PROJECT_FIELDS as readonly string[]).includes(d.field))?.field as typeof PROJECT_FIELDS[number] | undefined;
    if (!field) { problems.push(`project file: "${key}" is not a project setting; ignored (project settings: ${allowed.join(', ')}) (${file})`); continue; }
    if (v === undefined || v === null) continue;
    if (!validProjectValue(field, v)) { problems.push(`project file: "${key}" has the wrong shape (${JSON.stringify(v).slice(0, 80)}); ignored; write it with \`${COMMAND} config set --project ${SETTINGS.find((d) => d.field === field && d.project)?.key ?? key} <value>\` (${file})`); continue; }
    values[field] = v;
  }
  return { file, values: values as ProjectConfig, problems };
}
/**
 * Write <project>/.bs/config.json. The first time it creates the file, BS also writes .bs/.gitignore
 * (its own temp files only) and returns a note saying the file is meant to be committed or ignored.
 */
export function saveProjectConfig(file: string, values: ProjectConfig): string | undefined {
  const dir = resolve(file, '..');
  const isNew = !existsSync(file);
  if (!existsSync(dir)) mkdirSync(dir, { recursive: true });
  const gi = join(dir, '.gitignore');
  if (!existsSync(gi)) { try { writeFileSync(gi, '# BS temp files (config.json itself is meant to be shared; ignore it in the repo .gitignore to keep it local)\n*.tmp\n', { mode: 0o644 }); } catch { /* read-only: the note still says what to do */ } }
  const tmp = `${file}.${process.pid}.tmp`;
  writeFileSync(tmp, JSON.stringify(values, null, 2) + '\n', { mode: 0o644 });
  renameSync(tmp, file);
  if (!isNew) return undefined;
  let up = resolve(dir, '..'), git = false;
  for (;;) { if (existsSync(join(up, '.git'))) { git = true; break; } const n = resolve(up, '..'); if (n === up) break; up = n; }
  return git
    ? `created ${file}: commit it to share these settings with everyone on this repo, or add .bs/config.json to .gitignore to keep them to yourself`
    : `created ${file}`;
}
/** Setting a subagent model: unusable ids are refused. (Options are checked even before options mode is on.) */
function checkSubagentModels(sm: SubagentModelConfig, cfg: BsConfig, kind: string): void {
  const view: SubagentModelConfig = kind === 'submodelopts' ? { ...sm, mode: 'options' } : sm;
  const { errors } = subagentModelProblems(view, cfg);
  if (errors.length) throw new Error(`subagent model ${errors.join('; ')}`);
}
/** Overlay the project's settings (if any) on a config. */
export function withProject(cfg: BsConfig, cwd: string): BsConfig {
  const p = loadProjectConfig(cwd);
  if (!p.file || (!Object.keys(p.values).length && !p.problems.length)) return cfg;
  const out = { ...cfg, ...p.values } as BsConfig;
  const warnings: string[] = [...p.problems];
  if (p.values.subagentModel) {
    const sm = { ...DEFAULT_CONFIG.subagentModel, ...p.values.subagentModel } as SubagentModelConfig;
    const pr = subagentModelProblems(sm, cfg);
    warnings.push(...pr.warnings.map((w) => `project subagent_model ${w}`));
    // A project file is hand-edited: an unusable id is ignored (the user's setting stays), and said so.
    if (pr.errors.length) { out.subagentModel = cfg.subagentModel; warnings.push(`project subagent_model ignored: ${pr.errors.join('; ')} (${p.file})`); }
    else out.subagentModel = sm;
  }
  if (p.values.subagentEffort) out.subagentEffort = { ...DEFAULT_CONFIG.subagentEffort, ...p.values.subagentEffort };
  Object.defineProperty(out, 'projectFile', { value: p.file, enumerable: false, configurable: true, writable: true });
  Object.defineProperty(out, 'projectWarnings', { value: warnings, enumerable: false, configurable: true, writable: true });
  return out;
}
/** Problems found while applying the project's file (shown once at start). */
export function projectWarningsOf(cfg: BsConfig): string[] { return (cfg as { projectWarnings?: string[] }).projectWarnings ?? []; }
/** The project config file a config came from, if any. */
export function projectFileOf(cfg: BsConfig): string | undefined { return (cfg as { projectFile?: string }).projectFile; }

/** B43: the settings file holds what the user chose, not every default. A key is written when it is already in the
 *  file, when it differs from the default, or when this save sets it explicitly (`set`); `unset` keys are removed.
 *  A field deleted from cfg is removed too. Defaults added in a new version therefore never appear in the file. */
export function saveConfig(cfg: BsConfig, opts: { set?: string[]; unset?: string[] } = {}): void {
  const { sessionTargets: _t, ...rest } = cfg;
  const raw = readJson<Record<string, unknown>>(paths.config, {});
  // 0.2.13 wrote approvalKeyWindowMs: 250 (the default) into every file it saved; that was never a user choice.
  if (raw.approvalKeyWindowMs === 250) delete raw.approvalKeyWindowMs;
  const out: Record<string, unknown> = {};
  for (const [k, v] of Object.entries(rest)) {
    if (v === undefined || opts.unset?.includes(k)) continue;
    const isDefault = JSON.stringify(v) === JSON.stringify((DEFAULT_CONFIG as unknown as Record<string, unknown>)[k]);
    if (opts.set?.includes(k) || Object.prototype.hasOwnProperty.call(raw, k) || !isDefault) out[k] = v;
  }
  writeJson(paths.config, out, 0o600);
  if (typeof cfg.provider === 'string' && cfg.provider && typeof cfg.model === 'string' && cfg.model) publishSelection(cfg.provider, cfg.model);
}

export function loadStoredKeys(): Keys { return readJson<Keys>(paths.keys, {}); }

/** Harness home. Tests set BS_HARNESS_HOME. An isolated BS_HOME does not touch ~/.dsh. */
export function harnessDir(): string | undefined {
  if (process.env.BS_HARNESS_HOME) return process.env.BS_HARNESS_HOME;
  const home = process.env.BS_HOME;
  if (home && resolve(home) !== resolve(join(homedir(), '.bs'))) return undefined;
  return join(homedir(), '.dsh');
}

function credentialsFile(): string | undefined {
  const dir = harnessDir();
  return dir ? join(dir, '.credentials.yaml') : undefined;
}

function unquote(raw: string): string {
  const s = raw.trim();
  if ((s.startsWith('"') && s.endsWith('"')) || (s.startsWith("'") && s.endsWith("'"))) return s.slice(1, -1);
  return s;
}

/** Credential refs in the harness store. Values stay in memory; never log this. */
export function harnessRefs(): Record<string, string> {
  const file = credentialsFile();
  if (!file || !existsSync(file)) return {};
  const out: Record<string, string> = {};
  let inRefs = false;
  for (const line of readFileSync(file, 'utf8').split('\n')) {
    if (line === 'refs:' || line.startsWith('refs:')) { inRefs = true; continue; }
    if (inRefs && line && !line.startsWith(' ')) break;
    const m = /^  ([A-Za-z0-9_]+):\s*(.*)$/.exec(line);
    if (inRefs && m && m[2].trim()) out[m[1]] = unquote(m[2]);
  }
  return out;
}

function harnessRef(name: string): string | undefined {
  const v = harnessRefs()[name];
  return v && v.trim() ? v.trim() : undefined;
}

/** The ref name the harness profile looks up for this provider. */
export function refNameFor(provider: ProviderId, cfg?: BsConfig): string {
  const names = keyEnvFor(provider, cfg);
  return names[names.length - 1] ?? `BS_KEY_${provider.toUpperCase().replace(/-/g, '_')}`;
}

/** Write one ref. Leaves every other line, including oauth records, as it was. */
export function setHarnessRef(name: string, value: string | undefined): void {
  const file = credentialsFile();
  if (!file || !/^[A-Za-z_][A-Za-z0-9_]*$/.test(name)) return;
  mkdirSync(join(file, '..'), { recursive: true, mode: 0o700 });
  const text = existsSync(file) ? readFileSync(file, 'utf8') : 'version: 1\nrefs:\n';
  const lines = text.split('\n');
  let refsAt = lines.findIndex((l) => l === 'refs:' || l.startsWith('refs:'));
  if (refsAt < 0) { lines.unshift('refs:', 'version: 1'); refsAt = 1; }
  const next = value ? `  ${name}: ${JSON.stringify(value)}` : undefined;
  let replaced = false;
  const out: string[] = [];
  let inRefs = false;
  for (let i = 0; i < lines.length; i++) {
    const line = lines[i];
    if (i === refsAt) { out.push(line); inRefs = true; continue; }
    if (inRefs && line && !line.startsWith(' ')) { if (next && !replaced) out.push(next); inRefs = false; replaced = true; }
    if (inRefs && new RegExp(`^  ${name}:`).test(line)) { if (next) out.push(next); replaced = true; continue; }
    out.push(line);
  }
  if (next && !replaced) out.push(next);
  const body = out.join('\n').replace(/\n*$/, '\n');
  writeFileSync(file, body, { mode: 0o600 });
  chmodSync(file, 0o600);
}

/** Harness providers BS can call. Sign-in-only routes stay in the harness app. */
const HARNESS_ROUTES: Record<string, { baseURL: string; api: string; keyEnv: string }> = {
  opencode: { baseURL: 'https://opencode.ai/zen', api: 'anthropic-messages', keyEnv: 'OPENCODE_API_KEY' },
  'opencode-go': { baseURL: 'https://opencode.ai/zen/go', api: 'anthropic-messages', keyEnv: 'OPENCODE_GO_API_KEY' },
};

export function providersFile(): string | undefined {
  const dir = harnessDir();
  return dir ? join(dir, 'bs-providers.json') : undefined;
}

export function modelFile(): string | undefined {
  const dir = harnessDir();
  return dir ? join(dir, 'bs-model.json') : undefined;
}

/** The model block in a harness profile patch. Pure. */
export function selectionIn(text: string): { provider: string; model: string } | undefined {
  const i = text.indexOf('id: agent-default-model');
  if (i < 0) return undefined;
  const slice = text.slice(i, i + 600);
  const provider = /(?:^|\n)\s+provider:\s*(\S+)/.exec(slice)?.[1];
  const model = /(?:^|\n)\s+model:\s*(\S+)/.exec(slice)?.[1];
  if (!provider || !model) return undefined;
  return { provider: unquote(provider), model: unquote(model) };
}

export function readSharedSelection(): { provider: string; model: string; at?: number } | undefined {
  const file = modelFile();
  if (!file || !existsSync(file)) return undefined;
  try {
    const row = JSON.parse(readFileSync(file, 'utf8')) as { provider?: string; model?: string; at?: number };
    if (!row.provider || !row.model) return undefined;
    return { provider: row.provider, model: row.model, at: row.at };
  } catch { return undefined; }
}

function profilePatch(): string | undefined {
  const dir = harnessDir();
  if (!dir) return undefined;
  const file = join(dir, 'profiles', 'desktop', 'cordis.patch.yml');
  return existsSync(file) ? file : undefined;
}

/** Remember the selected model for the harness app, and write it into the profile block. */
export function publishSelection(provider: string, model: string): void {
  const file = modelFile();
  if (!file || !provider || !model) return;
  const cur = readSharedSelection();
  if (cur?.provider === provider && cur?.model === model) return;
  writeJson(file, { provider, model, at: Date.now() }, 0o600);
  const patch = profilePatch();
  if (!patch) return;
  const text = readFileSync(patch, 'utf8');
  const y = (s: string) => /[:#\s]/.test(s) ? JSON.stringify(s) : s;
  const i = text.indexOf('id: agent-default-model');
  if (i < 0) {
    writeFileSync(patch, `${text.replace(/\s*$/, '\n')}- id: agent-default-model\n  config:\n    provider: ${y(provider)}\n    model: ${y(model)}\n`, { mode: 0o600 });
    return;
  }
  const head = text.slice(0, i);
  const tail = text.slice(i);
  const end = tail.search(/\n- /);
  const body = end < 0 ? tail : tail.slice(0, end);
  const rest = end < 0 ? '' : tail.slice(end);
  const replaced = body.replace(/provider:\s*\S+/, `provider: ${y(provider)}`).replace(/model:\s*\S+/, `model: ${y(model)}`);
  writeFileSync(patch, head + replaced + rest, { mode: 0o600 });
}

export interface SharedProvider { name: string; baseURL: string; models: string[]; api?: string; keyEnv?: string; native?: boolean }

/** One row per provider. Names match ignoring case. The first spelling and URL win; model ids are united. */
export function mergeProviderRows(rows: SharedProvider[]): SharedProvider[] {
  const out: SharedProvider[] = [];
  for (const row of rows) {
    const hit = out.find((x) => x.name.toLowerCase() === row.name.toLowerCase());
    if (!hit) { out.push({ ...row, models: [...new Set(row.models)] }); continue; }
    if (hit.name === hit.name.toLowerCase() && row.name !== row.name.toLowerCase()) hit.name = row.name;
    if (!hit.baseURL && row.baseURL) hit.baseURL = row.baseURL;
    for (const id of row.models) if (id && !hit.models.includes(id)) hit.models.push(id);
    if (!hit.api && row.api) hit.api = row.api;
    if (!hit.keyEnv && row.keyEnv) hit.keyEnv = row.keyEnv;
    if (row.native) hit.native = true;
  }
  return out.filter((r) => r.name.toLowerCase() !== 'openrouter');
}

/** Provider blocks in a harness profile patch. OpenRouter's model list is left out. */
export function providersInProfile(text: string): SharedProvider[] {
  const start = text.indexOf('\n    providers:\n');
  if (start < 0) return [];
  const rest = text.slice(start + 1);
  const end = rest.search(/\n- id:/);
  const body = end < 0 ? rest : rest.slice(0, end);
  const rows: SharedProvider[] = [];
  let cur: SharedProvider | undefined;
  for (const line of body.split('\n')) {
    const inline = /^      ([A-Za-z0-9_.-]+):\s*\{\}\s*$/.exec(line);
    if (inline) { rows.push({ name: inline[1], baseURL: '', models: [], native: true }); cur = undefined; continue; }
    const key = /^      ([A-Za-z0-9_.-]+):\s*$/.exec(line);
    if (key) { cur = { name: key[1], baseURL: '', models: [] }; rows.push(cur); continue; }
    if (!cur) continue;
    const url = /^        baseURL:\s*(\S+)/.exec(line);
    const api = /^        api:\s*(\S+)/.exec(line);
    const env = /^        apiKeyEnv:\s*(\S+)/.exec(line);
    const id = /^          - id:\s*(\S+)/.exec(line);
    if (url) cur.baseURL = url[1].replace(/^["']|["']$/g, '');
    else if (api) cur.api = api[1];
    else if (env) cur.keyEnv = env[1];
    else if (id) cur.models.push(id[1].replace(/^["']|["']$/g, ''));
    else if (/^      \S+:\s*\{\}\s*$/.test(line)) { /* already captured */ }
  }
  return rows.filter((r) => r.name.toLowerCase() !== 'openrouter');
}

/** Add a provider the profile does not already have, matched ignoring case. */
export function addProfileProvider(text: string, row: SharedProvider): string {
  if (providersInProfile(text).some((p) => p.name.toLowerCase() === row.name.toLowerCase())) return text;
  const y = (s: string) => /[:#\s]/.test(s) ? JSON.stringify(s) : s;
  const lines = [`      ${row.name}:`];
  if (row.native && !row.baseURL) lines.push('        {}');
  else {
    if (row.api) lines.push(`        api: ${y(row.api)}`);
    if (row.baseURL) lines.push(`        baseURL: ${y(row.baseURL)}`);
    if (row.keyEnv) lines.push(`        apiKeyEnv: ${row.keyEnv}`);
    if (row.models.length) lines.push('        models:', ...row.models.map((id) => `          - id: ${y(id)}`));
  }
  const at = text.indexOf('\n- id:');
  const block = lines.join('\n') + '\n';
  if (at < 0) return text.replace(/\s*$/, '\n') + block;
  return text.slice(0, at) + '\n' + block + text.slice(at + 1);
}

/** Pull harness providers into BS config and publish BS providers for the harness app. Idempotent. */
export function syncProviders(): void {
  const file = providersFile();
  if (!file) return;
  const cfg = loadConfig();
  let changed = false;
  const sel = readSharedSelection() ?? selectionFromProfile();
  if (sel && (cfg.provider !== sel.provider || cfg.model !== sel.model)) {
    cfg.provider = sel.provider;
    cfg.model = sel.model;
    changed = true;
  }
  if (sel && sel.provider !== 'openrouter' && !cfg.providers[sel.provider]?.baseURL && !cfg.providers[sel.provider]?.native) {
    cfg.providers[sel.provider] = { baseURL: '', models: [sel.model], native: true, noKey: true };
    changed = true;
  }
  const profileText = (() => { const p = profilePatch(); if (!p) return ''; try { return readFileSync(p, 'utf8'); } catch { return ''; } })();
  const fromProfile = providersInProfile(profileText);
  const fromBs: SharedProvider[] = Object.entries(cfg.providers).map(([name, pc]) => ({ name, baseURL: pc.baseURL, models: pc.models, api: pc.api, keyEnv: pc.keyEnv, native: pc.native }));
  const merged = mergeProviderRows([...fromProfile, ...fromBs]);
  for (const row of merged) {
    const key = Object.keys(cfg.providers).find((k) => k.toLowerCase() === row.name.toLowerCase());
    const cur = key ? cfg.providers[key] : undefined;
    const next = {
      baseURL: row.baseURL || cur?.baseURL || '',
      models: row.models.length ? row.models : cur?.models ?? [],
      ...(row.api || cur?.api ? { api: row.api || cur?.api } : {}),
      ...(row.keyEnv || cur?.keyEnv ? { keyEnv: row.keyEnv || cur?.keyEnv } : {}),
      ...(! (row.baseURL || cur?.baseURL) || row.native || cur?.native ? { native: true, noKey: true } : {}),
      ...(cur?.noKey ? { noKey: true } : {}),
    };
    if (!key || key !== row.name || cur?.baseURL !== next.baseURL || cur.models.join() !== next.models.join()) {
      if (key && key !== row.name) delete cfg.providers[key];
      cfg.providers[row.name] = { ...cur, ...next, models: next.models };
      if (cfg.provider.toLowerCase() === row.name.toLowerCase()) cfg.provider = row.name;
      changed = true;
    }
  }
  let profileOut = profileText;
  for (const row of merged) if (row.baseURL) profileOut = addProfileProvider(profileOut, row);
  if (profileOut !== profileText) { const p = profilePatch(); if (p) writeFileSync(p, profileOut, { mode: 0o600 }); }
  for (const [name, known] of Object.entries(HARNESS_ROUTES)) {
    if (cfg.providers[name]?.baseURL || !harnessRef(known.keyEnv)) continue;
    cfg.providers[name] = { baseURL: known.baseURL, models: [], api: known.api, keyEnv: known.keyEnv };
    changed = true;
  }
  if (changed) saveConfig(cfg);
  const published: Record<string, unknown> = {};
  for (const [name, pc] of Object.entries(loadConfig().providers)) {
    published[name] = pc.baseURL
      ? { baseURL: pc.baseURL, ...(pc.models.length ? { models: pc.models } : {}), ...(pc.api ? { api: pc.api } : {}), ...(pc.keyEnv ? { apiKeyEnv: pc.keyEnv } : {}) }
      : { native: true, ...(pc.models.length ? { models: pc.models } : {}) };
  }
  writeJson(file, { providers: published }, 0o600);
}

function selectionFromProfile(): { provider: string; model: string } | undefined {
  const patch = profilePatch();
  if (!patch) return undefined;
  try { return selectionIn(readFileSync(patch, 'utf8')); } catch { return undefined; }
}

function harnessProfileProviders(): Record<string, any> {
  const dir = harnessDir();
  if (!dir) return {};
  const file = join(dir, 'profiles', 'desktop', 'cordis.patch.yml');
  if (!existsSync(file)) return {};
  try {
    const doc = readFileSync(file, 'utf8');
    const rows = parseYaml(doc);
    const hit = Array.isArray(rows) ? rows.find((r: any) => r?.id === 'llm-pi-ai') : undefined;
    return hit?.config?.providers ?? {};
  } catch { return {}; }
}

function parseYaml(text: string): unknown {
  // ponytail: a tiny scan for the providers block is enough; full YAML if js-yaml is already loaded.
  const start = text.indexOf('\n    providers:\n');
  if (start < 0) return [];
  const slice = text.slice(start + 1);
  const lines = slice.split('\n');
  const providers: Record<string, any> = {};
  let name = '';
  for (const line of lines) {
    if (line.startsWith('  - ') || (line && !line.startsWith(' '))) break;
    const head = /^      ([a-z0-9-]+):\s*$/.exec(line);
    if (head) { name = head[1]; providers[name] = providers[name] ?? {}; continue; }
    const field = /^        (baseURL|api|apiKeyEnv|displayName):\s*(.*)$/.exec(line);
    if (name && field) providers[name][field[1]] = unquote(field[2]);
  }
  return [{ id: 'llm-pi-ai', config: { providers } }];
}

export function saveKey(provider: ProviderId, key: string | undefined): void {
  const keys = loadStoredKeys();
  if (key && key.trim()) keys[provider] = key.trim(); else delete keys[provider];
  writeJson(paths.keys, keys, 0o600);
  setHarnessRef(refNameFor(provider), key?.trim() || undefined);
}

/** Env var names checked for a provider's key, in order. BS_* first, then the vendor's conventional name. */
export function keyEnvFor(provider: ProviderId, cfg?: BsConfig): string[] {
  if (provider === 'openrouter') return ['BS_OPENROUTER_API_KEY', 'OPENROUTER_API_KEY'];
  const pc = (cfg ?? loadConfig()).providers[provider];
  return [...new Set([bsKeyEnv(provider), ...(pc?.keyEnv ? [pc.keyEnv] : []), ...(preset(pc?.preset ?? provider)?.keyEnv ?? [])])];
}

/** Back-compat view used by help text: openrouter's env names. */
export const KEY_ENV = { openrouter: keyEnvFor('openrouter') };

export interface ResolvedKey { value?: string; source: 'env' | 'file' | 'harness' | 'none' | 'not-needed'; envName?: string }

/** B24: why a provider has no key, naming the env variable the user configured (not an internal one). */
export function missingKeyMessage(provider: ProviderId, cfg?: BsConfig): string {
  const c = cfg ?? loadConfig();
  const envs = keyEnvFor(provider, c);
  const own = provider === 'openrouter' ? 'OPENROUTER_API_KEY' : (c.providers[provider]?.keyEnv ?? envs[envs.length - 1] ?? bsKeyEnv(provider));
  const others = envs.filter((e) => e !== own);
  return `${provider} has no API key: env ${own} is not set${others.length ? ` (also checked ${others.join(', ')} and the BS key store)` : ''}. Export ${own}=… or run \`${COMMAND} login ${provider}\``;
}

export function providerNeedsKey(provider: ProviderId, cfg?: BsConfig): boolean {
  if (provider === 'openrouter') return true;
  const pc = (cfg ?? loadConfig()).providers[provider];
  return !(pc?.noKey ?? preset(pc?.preset)?.noKey);
}

export function resolveKey(provider: ProviderId, cfg?: BsConfig): ResolvedKey {
  for (const name of keyEnvFor(provider, cfg)) {
    const v = process.env[name];
    if (v && v.trim()) return { value: v.trim(), source: 'env', envName: name };
  }
  const stored = loadStoredKeys()[provider];
  if (stored) return { value: stored, source: 'file' };
  for (const name of keyEnvFor(provider, cfg)) {
    const fromHarness = harnessRef(name);
    if (fromHarness) return { value: fromHarness, source: 'harness', envName: name };
  }
  if (!providerNeedsKey(provider, cfg)) return { source: 'not-needed' };
  return { source: 'none' };
}

/** Every key BS may hand to the harness, by provider. */
export function allKeys(cfg: BsConfig): Record<string, string> {
  const out: Record<string, string> = {};
  for (const p of ['openrouter', ...Object.keys(cfg.providers)]) {
    const k = resolveKey(p, cfg).value;
    if (k) out[p] = k;
  }
  return out;
}

export function maskKey(k?: string): string {
  if (!k) return '(not set)';
  // B27: no prefix, no tail: a key is either set or not.
  return '••••••••';
}

/** Remove every known secret (and anything shaped like an OpenRouter key) from text bound for logs. */
export function redact(text: string, secrets: string[] = []): string {
  let out = text;
  for (const s of secrets) if (s && s.length >= 8) out = out.split(s).join('[redacted]');
  return out.replace(/sk-or-v1-[A-Za-z0-9]{8,}/g, 'sk-or-[redacted]').replace(/(authorization["']?\s*[:=]\s*["']?Bearer\s+)[^\s"']+/gi, '$1[redacted]');
}

/** Apply BS_* env overrides on top of the saved config. */
export function effectiveConfig(cwd = process.cwd()): BsConfig {
  const cfg = withProject(loadConfig(), cwd);
  if (process.env.BS_MODEL_VARIANT !== undefined) cfg.modelVariant = parseVariant(process.env.BS_MODEL_VARIANT);
  if (process.env.BS_PROVIDER) cfg.provider = process.env.BS_PROVIDER;
  if (process.env.BS_MODEL) cfg.model = process.env.BS_MODEL;
  normalizeModelRef(cfg);
  const envMode = process.env.BS_PERMISSION_MODE || process.env.BS_MODE;
  if (envMode) cfg.mode = resolveModeId(envMode) ?? cfg.mode;
  if (process.env.BS_EFFORT) cfg.effort = resolveEffort(process.env.BS_EFFORT);
  if (process.env.BS_SANDBOX) cfg.sandbox = resolveSandbox(process.env.BS_SANDBOX) ?? cfg.sandbox;
  if (process.env.BS_TOOL_NETWORK) cfg.toolNetwork = truthy(process.env.BS_TOOL_NETWORK);
  if (process.env.BS_BASE_URL) cfg.providers = { ...cfg.providers, custom: { ...(cfg.providers.custom ?? { models: [] }), baseURL: process.env.BS_BASE_URL } };
  if (process.env.BS_MAX_STEPS && /^\d+$/.test(process.env.BS_MAX_STEPS)) cfg.maxSteps = Number(process.env.BS_MAX_STEPS);
  if (process.env.BS_MAX_AGENTS && /^\d+$/.test(process.env.BS_MAX_AGENTS)) cfg.maxAgents = Number(process.env.BS_MAX_AGENTS);
  if (process.env.BS_KV_CACHE_TTL && /^\d+$/.test(process.env.BS_KV_CACHE_TTL)) cfg.kvCacheTtl = Number(process.env.BS_KV_CACHE_TTL);
  if (process.env.BS_COMPACT_THRESHOLD && /^\d+$/.test(process.env.BS_COMPACT_THRESHOLD)) cfg.compactThreshold = Number(process.env.BS_COMPACT_THRESHOLD);
  if (process.env.BS_AGENTS_SKILLS) cfg.agentsSkills = /^(1|true|yes|on)$/i.test(process.env.BS_AGENTS_SKILLS);
  if (process.env.BS_VISION_MODEL) cfg.visionModel = process.env.BS_VISION_MODEL;
  if (cfg.provider === 'deepseek' && !cfg.providers.deepseek) { cfg.provider = 'openrouter'; if (!cfg.model.includes('/')) cfg.model = `deepseek/${cfg.model}`; }
  return cfg;
}

/** '' | nitro | floor | exacto ('off'/'none'/'default' = ''). Throws on anything else. */
export function parseVariant(v: string): string {
  const x = v.trim().replace(/^:/, '').toLowerCase();
  if (x === '' || x === 'off' || x === 'none' || x === 'default') return '';
  if ((ROUTING_VARIANTS as readonly string[]).includes(x)) return x;
  if (x === 'online') throw new Error(':online is deprecated by OpenRouter (use its web_search tool); variants: nitro | floor | exacto | off');
  throw new Error(`unknown OpenRouter variant ${v} (nitro | floor | exacto | off)`);
}

const NAME_RE = /^[a-z0-9][a-z0-9_-]{0,23}$/;
/** "inherit" | "options" | a target (`model`, `provider:model`, with any variant suffix). */
export function parseSubagentModel(v: string, prev: SubagentModelConfig): SubagentModelConfig {
  const x = v.trim();
  if (x === '' || /^(inherit|pinned|pin|parent|default)$/i.test(x)) return { ...prev, mode: 'inherit' };
  if (/^options$/i.test(x)) { if (!prev.options?.length) throw new Error('no subagent model options yet; set subagent_model_options first'); return { ...prev, mode: 'options' }; }
  if (/\s/.test(x)) throw new Error('a subagent model is one id: model, provider:model, optionally with a :nitro/:floor/:exacto suffix');
  return { ...prev, mode: 'fixed', model: x };
}
/**
 * Is a subagent model reference usable under this config? An unknown provider prefix or a bare id on
 * OpenRouter (whose ids are vendor/model) is an error; a bring-your-own id outside the provider's list only warns.
 */
export function subagentRefProblem(ref: string, cfg: BsConfig): { error?: string; warn?: string } {
  const providers = cfg.providers ?? {};
  let provider = cfg.provider, model = ref;
  const i = ref.indexOf(':');
  if (i > 0) {
    const p = ref.slice(0, i), rest = ref.slice(i + 1);
    if (!p.includes('/') && (p === 'openrouter' || providers[p])) { provider = p; model = rest; }
    else if (!p.includes('/') && !/^(free|nitro|floor|exacto|online|thinking|beta|extended)$/.test(rest)) {
      return { error: `${ref}: unknown provider "${p}" (known: ${['openrouter', ...Object.keys(providers)].join(', ')})` };
    }
  }
  if (!model) return { error: `${ref}: no model id after the provider` };
  if (provider === 'openrouter') {
    if (!model.split(':')[0].includes('/')) return { error: `${ref}: not an OpenRouter model id (they look like vendor/model, e.g. deepseek/deepseek-v4-flash)` };
    return {};
  }
  const pc = providers[provider];
  if (!pc) return { error: `${ref}: provider ${provider} is not configured` };
  // B28: with a known model list, an id outside it is a typo far more often than a hidden model: refuse.
  // With no list (the endpoint could not be listed), it can only be sent as typed: warn.
  if (!pc.models.includes(model) && !(pc.fallbackModels ?? []).includes(model)) {
    if (pc.models.length) return { error: `${ref}: ${provider} has no model ${model} (its models: ${pc.models.slice(0, 12).join(', ')}${pc.models.length > 12 ? ', …' : ''}); add it with \`${COMMAND} providers add ${provider} --base-url ${pc.baseURL} --models ${[...pc.models, model].join(',')}\`` };
    return { warn: `${ref}: ${provider} has no model list, so ${model} cannot be checked; it is sent as typed` };
  }
  return {};
}
/** Every subagent model id in force under `sm`, checked. */
export function subagentModelProblems(sm: SubagentModelConfig | undefined, cfg: BsConfig): { errors: string[]; warnings: string[] } {
  const refs = !sm ? [] : sm.mode === 'fixed' ? [sm.model ?? ''] : (sm.options ?? []).map((o) => o.model);
  const errors: string[] = [], warnings: string[] = [];
  for (const r of refs) { const p = subagentRefProblem(r, cfg); if (p.error) errors.push(p.error); if (p.warn) warnings.push(p.warn); }
  return { errors, warnings };
}

/** "name=target|note; name2=target|note" (empty = none). */
export function parseModelOptions(v: string): SubagentModelOption[] {
  return splitOptions(v).map(([name, value, note]) => {
    if (!value || /\s/.test(value)) throw new Error(`option ${name}: give one model id (name=model|note)`);
    return { name, model: value, note };
  });
}
export function parseSubagentEffort(v: string, prev: SubagentEffortConfig): SubagentEffortConfig {
  const x = v.trim();
  if (x === '' || /^(inherit|pinned|pin|parent|default)$/i.test(x)) return { ...prev, mode: 'inherit' };
  if (/^options$/i.test(x)) { if (!prev.options?.length) throw new Error('no subagent effort options yet; set subagent_effort_options first'); return { ...prev, mode: 'options' }; }
  const e = resolveEffort(x);
  if (!REASONING_EFFORTS.includes(e)) throw new Error(`unknown reasoning effort ${v} (inherit | options | ${REASONING_EFFORTS.join(' | ')})`);
  return { ...prev, mode: 'fixed', effort: e };
}
export function parseEffortOptions(v: string): SubagentEffortOption[] {
  return splitOptions(v).map(([name, value, note]) => {
    const e = resolveEffort(value);
    if (!REASONING_EFFORTS.includes(e)) throw new Error(`option ${name}: unknown effort ${value} (${REASONING_EFFORTS.join(' | ')})`);
    return { name, effort: e, note };
  });
}
function splitOptions(v: string): [string, string, string][] {
  const out: [string, string, string][] = [];
  for (const part of v.split(/;|\n/).map((x) => x.trim()).filter(Boolean)) {
    const m = /^([^=]+)=([^|]*)(?:\|(.*))?$/.exec(part);
    if (!m) throw new Error(`bad option "${part}": use name=value|note`);
    const name = m[1].trim().toLowerCase();
    if (!NAME_RE.test(name)) throw new Error(`option name ${m[1].trim()}: use a-z, 0-9, - or _ (max 24)`);
    if (out.some((o) => o[0] === name)) throw new Error(`option ${name} appears twice`);
    const note = (m[3] ?? '').trim();
    if (!note) throw new Error(`option ${name}: add a note on when to use it (name=value|note)`);
    out.push([name, m[2].trim(), note]);
  }
  return out;
}
export function formatModelOptions(o: SubagentModelOption[] = []): string { return o.map((x) => `${x.name}=${x.model}|${x.note}`).join('; '); }
export function formatEffortOptions(o: SubagentEffortOption[] = []): string { return o.map((x) => `${x.name}=${x.effort}|${x.note}`).join('; '); }

export const truthy = (v: string | undefined): boolean => /^(1|true|yes|on)$/i.test(String(v ?? '').trim());

/**
 * Settings keys, named like the reference CLI's settings (snake_case). The older camelCase BS
 * names keep working as aliases. `kind` drives parsing for `config set`.
 */
export interface SettingDef { key: string; field: keyof BsConfig; kind: 'string' | 'bool' | 'list' | 'mode' | 'harnessmode' | 'effort' | 'sandbox' | 'channel' | 'permsel' | 'fallback' | 'variant' | 'submodel' | 'submodelopts' | 'subeffort' | 'subeffortopts' | 'vision' | 'int'; aliases: string[]; help: string; project?: boolean }
export const SETTINGS: SettingDef[] = [
  { key: 'default_model', field: 'model', kind: 'string', aliases: ['model'], help: 'model id' },
  { key: 'permission_mode', field: 'mode', kind: 'mode', aliases: ['mode', 'default_permission_mode'], help: 'plan | default (ask) | auto | dont-ask | always-approve' },
  { key: 'reasoning_effort', field: 'effort', kind: 'effort', aliases: ['effort', 'model_reasoning_effort'], help: 'default | off | minimal | low | medium | high | xhigh | max (each model takes only the levels its provider lists)' },
  { key: 'sandbox', field: 'sandbox', kind: 'sandbox', aliases: ['sandbox_mode'], help: "'' (follow mode) | workspace | read-only | strict | off (sandbox_mode: enforce = follow mode, off)" },
  { key: 'tool_network', field: 'toolNetwork', kind: 'bool', aliases: ['toolNetwork', 'network_access'], help: 'network for shell commands (default false)' },
  { key: 'web_search', field: 'webTools', kind: 'bool', aliases: ['webTools', 'web_tools'], help: 'web_search + web_fetch through your OpenRouter key (default: on for OpenRouter, OpenCode and OpenCode Go models, off otherwise)' },
  { key: 'web_model', field: 'webModel', kind: 'string', aliases: ['webModel'], help: "OpenRouter model that runs web_search/web_fetch ('' = your model when on OpenRouter, else the default free model)" },
  { key: 'auto_update', field: 'updateCheck', kind: 'bool', aliases: ['updateCheck', 'check_for_updates'], help: 'daily update notice (default true)' },
  { key: 'update_channel', field: 'updateChannel', kind: 'channel', aliases: ['updateChannel'], help: 'stable | beta' },
  { key: 'show_thinking_blocks', field: 'showThinking', kind: 'bool', aliases: ['showThinking', 'thinking'], help: 'show thinking in the TUI (default true)' },
  { key: 'remember_tool_approvals', field: 'rememberToolApprovals', kind: 'bool', aliases: ['rememberToolApprovals'], help: 'offer "always allow" on approvals (default true)' },
  { key: 'plan_mode', field: 'planMode', kind: 'bool', aliases: ['planMode'], help: 'plan mode available (default true); false = --no-plan' },
  { key: 'show_tips', field: 'showTips', kind: 'bool', aliases: ['showTips'], help: 'tip lines under the welcome card (default false)' },
  { key: 'default_selected_permission', field: 'defaultSelectedPermission', kind: 'permsel', aliases: ['defaultSelectedPermission'], help: 'allow | deny: the row approval prompts preselect' },
  { key: 'approval_key_window_ms', field: 'approvalKeyWindowMs', kind: 'int', aliases: ['approvalKeyWindowMs'], help: 'approval dialogs: a first-key y / a / n answers only if no other key follows within this many ms (default 250; 0 = at once, so a message starting with y / a / n can answer)' },
  { key: 'rules', field: 'rules', kind: 'string', aliases: ['append_system_prompt', 'instructions'], help: 'extra system-prompt instructions' },
  { key: 'provider', field: 'provider', kind: 'string', aliases: [], help: 'openrouter or an added provider (bring your own key)' },
  { key: 'vision_model', field: 'visionModel', kind: 'vision', aliases: ['visionModel'], help: 'model offered for image prompts when the selected one has no image input (unset = none)', project: true },
  { key: 'fallback_models', field: 'fallbackModels', kind: 'fallback', aliases: ['fallbackModels', 'fallback'], help: 'ordered comma list tried on 429/unavailable; none = no fallback; unset = free chain on :free only', project: true },
  { key: 'model_variant', field: 'modelVariant', kind: 'variant', aliases: ['modelVariant', 'variant'], help: 'OpenRouter routing for non-:free models: nitro | floor | exacto | off', project: true },
  { key: 'subagent_model', field: 'subagentModel', kind: 'submodel', aliases: ['subagentModel', 'subagents'], help: 'inherit (pinned to yours) | <model or provider:model> | options', project: true },
  { key: 'subagent_model_options', field: 'subagentModel', kind: 'submodelopts', aliases: ['subagentModelOptions'], help: '"name=model|when to use it; …" (used with subagent_model options)', project: true },
  { key: 'subagent_effort', field: 'subagentEffort', kind: 'subeffort', aliases: ['subagentEffort'], help: 'inherit | off..max | options', project: true },
  { key: 'subagent_effort_options', field: 'subagentEffort', kind: 'subeffortopts', aliases: ['subagentEffortOptions'], help: '"name=effort|when to use it; …" (used with subagent_effort options)', project: true },
  { key: 'openrouter_models', field: 'openrouterModels', kind: 'list', aliases: ['openrouterModels'], help: 'extra OpenRouter models to offer' },
  { key: 'max_steps', field: 'maxSteps', kind: 'int', aliases: ['maxSteps', 'max_turns'], help: 'stop a turn after this many tool calls (default 0 = no limit)' },
  { key: 'max_repeat_tool_calls', field: 'maxRepeatToolCalls', kind: 'int', aliases: ['maxRepeatToolCalls'], help: 'stop a turn when one identical tool call repeats this many times in a row (default 0 = off)' },
  { key: 'max_subagents', field: 'maxSubagents', kind: 'int', aliases: ['maxSubagents'], help: 'most subagents running at once (default 40)' },
  { key: 'max_agents', field: 'maxAgents', kind: 'int', aliases: ['maxAgents', 'max_concurrent_agents'], help: 'most agents running at once counting the main one (0 = off; children capped at max_agents - 1; 1 = no delegation)', project: true },
  { key: 'kv_cache_ttl', field: 'kvCacheTtl', kind: 'int', aliases: ['kvCacheTtl'], help: 'delete saved KV-cache slot files in ~/.bs/kv-cache after this many hours (default 12; 0 = keep forever)' },
  { key: 'compact_threshold', field: 'compactThreshold', kind: 'int', aliases: ['compactThreshold'], help: 'compact when the conversation fills this percent of the window (0 = the backend\'s default; lower compacts sooner)' },
  { key: 'harness_mode', field: 'harnessMode', kind: 'harnessmode', aliases: ['harnessMode'], help: 'ptc (stock PTC preset, fork delegation) | standard (native executor); default ptc' },
  { key: 'team', field: 'team', kind: 'bool', aliases: ['agentTeam', 'agent_team'], help: 'agent teamwork on for new sessions (default true); per-session toggle still wins' },
  { key: 'agents_skills', field: 'agentsSkills', kind: 'bool', aliases: ['agentsSkills'], help: 'also load ~/.agents/skills (default false)' },
];
export function findSetting(key: string): SettingDef | undefined {
  const k = key.trim();
  return SETTINGS.find((s) => s.key === k || s.aliases.includes(k)) ?? SETTINGS.find((s) => s.key === k.toLowerCase().replace(/-/g, '_'));
}
/** Parse and apply one setting; throws with a readable message on a bad value. */
export function applySetting(cfg: BsConfig, key: string, value: string): SettingDef {
  const def = findSetting(key);
  if (!def) throw new Error(`unknown setting ${key}; known: ${SETTINGS.map((s) => s.key).join(', ')}`);
  const v = value.trim();
  let out: unknown;
  switch (def.kind) {
    case 'bool': if (!/^(1|0|true|false|yes|no|on|off)$/i.test(v)) throw new Error(`${def.key} takes true or false`); out = truthy(v); break;
    case 'list': out = v.split(',').map((x) => x.trim()).filter(Boolean); break;
    case 'fallback': out = /^(none|off|\[\])$/i.test(v) ? [] : v.split(',').map((x) => x.trim()).filter(Boolean); break;
    case 'vision': out = /^(none|off)?$/i.test(v) ? undefined : qualifyVision(v, cfg); break;
    case 'variant': out = parseVariant(v); break;
    case 'submodel': out = parseSubagentModel(v, cfg.subagentModel ?? { mode: 'inherit' }); checkSubagentModels(out as SubagentModelConfig, cfg, def.kind); break;
    case 'submodelopts': { const options = parseModelOptions(v); const prev = cfg.subagentModel ?? { mode: 'inherit' }; out = { ...prev, options, ...(options.length ? {} : prev.mode === 'options' ? { mode: 'inherit' } : {}) }; checkSubagentModels(out as SubagentModelConfig, cfg, def.kind); break; }
    case 'subeffort': out = parseSubagentEffort(v, cfg.subagentEffort ?? { mode: 'inherit' }); break;
    case 'subeffortopts': { const options = parseEffortOptions(v); const prev = cfg.subagentEffort ?? { mode: 'inherit' }; out = { ...prev, options, ...(options.length ? {} : prev.mode === 'options' ? { mode: 'inherit' } : {}) }; break; }
    case 'mode': out = resolveModeId(v); if (!out) throw new Error(`unknown permission mode ${v} (${def.help})`); break;
    case 'harnessmode': if (v !== 'ptc' && v !== 'standard') throw new Error('harness_mode must be ptc or standard'); out = v; break;
    case 'effort': out = resolveEffort(v); if (!['', ...REASONING_EFFORTS].includes(out as string)) throw new Error(`unknown reasoning effort ${v} (default | ${REASONING_EFFORTS.join(' | ')})`); break;
    case 'permsel': if (!/^(allow|deny)$/i.test(v)) throw new Error('default_selected_permission takes allow or deny'); out = v.toLowerCase(); break;
    case 'sandbox':
      if (/^observe$/i.test(v)) throw new Error('sandbox observe (log-only) is not available: the harness sandbox either confines a command or does not run it');
      out = v === '' || /^(default|enforce)$/i.test(v) ? '' : resolveSandbox(v); if (out === undefined) throw new Error(`unknown sandbox ${v} (${def.help})`); break;
    case 'int': if (!/^\d{1,6}$/.test(v)) throw new Error(`${def.key} takes a whole number (0 = off)`); out = Number(v); break;
    case 'channel': if (v !== 'stable' && v !== 'beta') throw new Error('update_channel must be stable or beta'); out = v; break;
    default: out = v;
  }
  if (def.field === 'model') {
    // B33: `config set model provider:model` saves the provider and the bare id.
    const t = splitModelRef(v, cfg);
    if (t.provider) { if (!t.model) throw new Error(`${v}: no model id after the provider`); cfg.provider = t.provider; out = t.model; }
  }
  if (out === undefined) delete (cfg as any)[def.field]; else (cfg as any)[def.field] = out;
  return def;
}
/** A setting's value for display (options lists in their `name=value|note` form). */
export function settingValue(cfg: Partial<BsConfig>, def: SettingDef): unknown {
  if (def.kind === 'submodel') { const m = cfg.subagentModel; return m ? (m.mode === 'fixed' ? m.model : m.mode) : undefined; }
  if (def.kind === 'subeffort') { const m = cfg.subagentEffort; return m ? (m.mode === 'fixed' ? m.effort : m.mode) : undefined; }
  if (def.kind === 'submodelopts') return cfg.subagentModel ? formatModelOptions(cfg.subagentModel.options) : undefined;
  if (def.kind === 'subeffortopts') return cfg.subagentEffort ? formatEffortOptions(cfg.subagentEffort.options) : undefined;
  return cfg[def.field];
}
export function settingsView(cfg: BsConfig): Record<string, unknown> {
  const o: Record<string, unknown> = {};
  for (const s of SETTINGS) o[s.key] = settingValue(cfg, s);
  o.permissions = cfg.permissions;
  o.mcp_servers = Object.fromEntries(Object.entries(cfg.mcpServers).map(([n, m]) => [n, { ...m, env: m.env ? Object.fromEntries(Object.keys(m.env).map((k) => [k, '••••'])) : undefined, headers: m.headers ? Object.fromEntries(Object.keys(m.headers).map((k) => [k, '••••'])) : undefined }]));
  o.providers = cfg.providers;
  return o;
}

/** Key names BS can import from a .env file: the provider's env names, plus BS_<NAME>_API_KEY. */
export function importableKeyNames(cfg: BsConfig): Record<string, string> {
  const out: Record<string, string> = {};
  for (const p of ['openrouter', ...Object.keys(cfg.providers)]) for (const n of keyEnvFor(p, cfg)) out[n] = p;
  return out;
}

export interface EnvKeyHit { file: string; name: string; provider: string; value: string }
/** Minimal dotenv parser: KEY=value, optional `export`, quotes, # comments. */
export function parseDotenv(text: string): Record<string, string> {
  const out: Record<string, string> = {};
  for (const raw of text.split(/\r?\n/)) {
    const m = /^\s*(?:export\s+)?([A-Za-z_][A-Za-z0-9_]*)\s*=\s*(.*)$/.exec(raw);
    if (!m) continue;
    let v = m[2].trim();
    if ((v.startsWith('"') && v.endsWith('"')) || (v.startsWith("'") && v.endsWith("'"))) v = v.slice(1, -1);
    else v = v.replace(/\s+#.*$/, '');
    out[m[1]] = v;
  }
  return out;
}
/**
 * Provider keys sitting in .env files (project .env, .env.local, ~/.env). BS never uses these
 * on its own; the TUI offers to import them into the keys store, headless runs print a hint.
 * Keys already stored (or exported) are skipped.
 */
export function findEnvKeys(cfg: BsConfig, cwd: string): EnvKeyHit[] {
  const names = importableKeyNames(cfg);
  const files = [join(cwd, '.env'), join(cwd, '.env.local'), join(homedir(), '.env')];
  const seen = new Set<string>();
  const out: EnvKeyHit[] = [];
  for (const f of files) {
    const abs = resolve(f);
    if (seen.has(abs) || !existsSync(abs)) continue;
    seen.add(abs);
    let vars: Record<string, string>;
    try { vars = parseDotenv(readFileSync(abs, 'utf8')); } catch { continue; }
    for (const [n, v] of Object.entries(vars)) {
      const p = names[n];
      if (!p || !v) continue;
      const cur = resolveKey(p, cfg);
      if (cur.value === v.trim()) continue;
      if (cur.source !== 'none') continue;
      if (out.some((h) => h.provider === p)) continue;
      out.push({ file: abs, name: n, provider: p, value: v.trim() });
    }
  }
  return out;
}
