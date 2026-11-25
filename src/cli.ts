#!/usr/bin/env node
import './env.js';
import './compile-cache.js';
import { mark } from './perf.js';
import { EditTracker, renderDiffText } from './diff.js';
import { pasteStdin } from './tui/paste.js';
import { createInterface } from 'node:readline';
import { resolve } from 'node:path';
import { existsSync, readFileSync, statSync } from 'node:fs';
import { NAME, COMMAND, VERSION, LOGO, PACKAGE_ROOT } from './brand.js';
import { effectiveConfig, loadConfig, splitModelRef, saveConfig, saveKey, resolveKey, maskKey, paths, ensureHome, keyEnvFor, providerNeedsKey, missingKeyMessage, findEnvKeys, parseVariant, truthy, DEFAULT_FREE_CHAIN, projectFileOf, projectWarningsOf, syncProviders, type ProviderId, type BsConfig } from './config.js';
import { MODES, getMode, resolveModeId, resolveSandbox, resolveEffort, presetFor, isStrict, EFFORTS } from './modes.js';
import { die, UNSUPPORTED, SUBCOMMANDS, HIDDEN_SUBCOMMANDS, bridgeModule, cmdVersion, cmdInspect, cmdConfig, cmdSessions, cmdExport, cmdUsage, cmdDu, cmdMcp, cmdWorktree, createWorktree, cmdLogin, cmdLogout, cmdCompletions, TOP_FLAGS } from './commands.js';
import { listSessions, findSessionMatches, dropEmptySession, findSession } from './sessions.js';
import { summarizeVerify, verifyTree } from './integrity.js';
import { shortLabel, specFromOpenRouter, describeSpec, resolveLevel } from './reasoning.js';
import { reasoningFor, ensureReasoningData, effortLine, effortSent, modelsFor, reasoningLabel, fetchOpenRouterModels, refreshOpenRouterModels, curatedProblems, OPENROUTER_CURATED, formatTarget, isVisionModel, imageSupport, checkImageSupport, visionTarget, wireModel, variantSkipped, type FallbackTarget } from './models.js';
import { describeFallback } from './commands.js';
import { subagentPlan, describePlan } from './subagents.js';
import { imageInputMessage } from './harness.js';
import { PRESETS, preset, validProviderName, bsKeyEnv, detectProviders, listEndpointModels, validateOpenRouterKey, looksLikeOpenRouterKey, OPENROUTER_BASE } from './providers.js';
import { loadImage, describeAttachment, extractImageRefs, type ImageAttachment } from './images.js';
import { runUpdate, checkStatus, startupNotice, updateNoticeEnabled, channelOf, installer, verifyInstall, cachedManifestPath, type Channel } from './update.js';
import { DISABLED_PLUGINS, WEB_PLUGINS, webStatus, webToolsWanted } from './harness.js';
import { homedir } from 'node:os';
import { listSkills, skillRoots } from './skills.js';
import { CREDITS_TEXT } from './credits.js';
import { Harness, errorText, errorCode, toolFailLine, harnessInstalled, dshBin } from './harness.js';

/** Undoes the TUI's terminal setup; set once the screen module has loaded (it loads lazily with the TUI). */
let leaveTerminal = (): void => {};

const HELP = `${NAME} ${VERSION}

Usage
  ${COMMAND} [options] [prompt]              open the TUI (optionally sending a first prompt)
  ${COMMAND} -p "task" [options]             headless: run one task, print the answer, exit

Commands (subcommands come first)
  login [provider] [--import-env]       save an API key (OpenRouter by default); --import-env offers keys found in .env files
  login --status                        which key each provider uses (saved file, env var, or none); keys are never shown
  logout [provider|--all]               remove stored keys
  config show|get|set|unset|path        settings (\`config show\` lists every key)
  models [--live] [--vision] [--check]  curated models, the live OpenRouter list, or --check the built-in ids against it
  sessions list|search|delete|rename|show   saved sessions (list: -n N, --all, --json)
  export <session> [file] [-c] [--json] transcript as markdown (or JSON) to stdout, a file, or the clipboard
  usage [session] [turn] [--json]       token usage per turn
  mcp list|add|remove|enable|disable|doctor   MCP servers
  worktree create|list|show|rm|gc       git worktrees for isolated sessions (gc [--dry-run] [--max-age 7d] [-f])
  doctor [--json]                       check node, backend, keys, sandbox, network, install integrity
  inspect [--json]                      what a session here would load (mode, sandbox, hidden paths, MCP, skills)
  update [--check] [--json] [--version X] [--alpha|--stable] [--force] [--verify]
  du [--json]                           disk use of the BS folder
  completions bash|zsh|fish · version [--json] [--credits]
  providers list|add|detect|use|vision|reasoning|remove  bring-your-own-key providers (OpenAI-compatible URLs); \`login <provider>\` stores their keys;
                                        \`providers vision <name> a,b\` marks the models that accept images,
                                        \`providers reasoning <name> a,b [--levels low,high]\` the ones that take a reasoning effort
                                        (OpenRouter models need nothing: BS reads their levels from OpenRouter)

Options
      --harness-mode <mode>            ptc (stock PTC preset + fork delegation, default) | standard (native executor)
      --team <on|off>                  agent teamwork for new sessions (default on; per-session toggle still wins)
      --permission-mode <mode>         plan | default (ask) | auto | dont-ask | always-approve
      --always-approve                 no sandbox, no approvals (aliases --yolo, --dangerously-skip-permissions)
      --sandbox <profile>              workspace | read-only | strict | off (default: follows the mode)
      --tool-network                   let shell commands use the network this run (default: blocked)
      --allow <rule> / --deny <rule>   tool rules, e.g. "Bash(git status)", "Bash(npm:*)", "Write" (repeatable)
      --tools <a,b> / --disallowed-tools <a,b>   only these tools / never these tools
  -m, --model <id>                     model id (default: poolside/laguna-s-2.1:free)
      --variant <nitro|floor|exacto|off>  OpenRouter routing for non-:free models (shown as model:variant)
      --reasoning-effort <level>       default | off | minimal | low | medium | high | xhigh | max (alias --effort);
                                       only levels the model lists (\`${COMMAND} models\` shows them)
      --rules <text>                   extra system-prompt instructions (alias --append-system-prompt)
  -p, --print                          headless (alias --single); prompt from args, --prompt-file or stdin
      --prompt-file <file>             read the prompt from a file
      --output-format <fmt>            headless output: plain | json | streaming-json
      --allow-declines                 headless: exit 0 even when a tool call was declined (default: exit 3)
  -r, --resume [id|text]               resume a session: id, id prefix, title (prefix, words) or message text; no value: latest here
  -c, --continue                       resume the latest session in this folder
  -w, --worktree[=name]                start in a new git worktree (--worktree-ref <ref> to branch from)
      --no-plan                        disable plan mode for this run
      --disable-web-search             keep web search/fetch tools off
      --no-alt-screen                  render in the normal screen buffer
      --no-mouse                       leave the mouse to the terminal (no click / wheel; also BS_NO_MOUSE=1)
      --cwd <dir>                      workspace directory (default: current directory)
      --provider <name>                openrouter (default) or one added with \`${COMMAND} providers add\`
  -i, --image <path>                   attach an image (repeatable; also @file.png in the prompt)
  -v, --version · -h, --help

One key is enough: an OpenRouter key (https://openrouter.ai/keys). BS never reads keys from .env
files on its own; \`${COMMAND} login --import-env\` (or the TUI) offers to import them.

Environment
  BS_HOME (default ~/.bs) · BS_OPENROUTER_API_KEY / OPENROUTER_API_KEY
  BS_PERMISSION_MODE · BS_SANDBOX · BS_TOOL_NETWORK=1 · BS_EFFORT · BS_MODEL · BS_PROVIDER · BS_VISION_MODEL
  BSCODE_NO_UPDATE_CHECK=1 turns off the daily update notice · BSCODE_UPDATE_CHANNEL=beta

Permission modes   (BS name · --permission-mode value · sandbox level)
${MODES.map((m) => `  ${m.id.padEnd(15)} ${m.ref.padEnd(18)} ${m.harnessPreset.padEnd(19)} ${m.blurb}`).join('\n')}
  acceptEdits is accepted and runs as auto. Full table: COMMANDS.md.
  Shift+Tab cycles ask → plan → auto → always-approve; /ask, /plan, /auto, /dont-ask, /always-approve set one. always-approve runs commands unsandboxed.
`;

type FlagVal = string | boolean | string[];
interface Args { sub?: string; flags: Record<string, FlagVal>; rest: string[]; images: string[] }
const SUBS = new Set([...SUBCOMMANDS, ...HIDDEN_SUBCOMMANDS, 'provider', 'v', 'disk-usage', ...Object.keys(UNSUPPORTED)]);
/** Reference CLI flags this backend cannot honor, with the reason. */
const UNSUPPORTED_FLAGS: Record<string, string> = {
  'max-turns': 'the harness has no turn limit setting',
  'json-schema': 'structured output needs provider-side JSON schema support the harness does not expose',
  'include-partial-messages': 'use --output-format streaming-json (every update is streamed)',
  'prompt-json': 'ACP prompt blocks are built by BS; pass text with -p or --prompt-file',
  verbatim: 'BS always sends the prompt as typed',
  'session-id': 'the harness assigns session ids',
  'fork-session': 'the harness cannot fork a session',
  'load-session': 'use --resume <id>',
  'compaction-mode': 'compaction is automatic in the harness (use /compact in the TUI)',
  'compaction-detail': 'compaction is automatic in the harness',
  'system-prompt-override': 'the harness system prompt is fixed; add instructions with --rules',
  'system-prompt': 'the harness system prompt is fixed; add instructions with --rules',
  agent: 'named sub-agent profiles are not available on this backend',
  agents: 'named sub-agent profiles are not available on this backend',
  'no-subagents': 'the harness sub-agents are part of its tool set',
  leader: 'no leader process on this backend', 'no-leader': 'no leader process on this backend', 'leader-socket': 'no leader process on this backend',
  'local-workspace': 'remote workspaces are a hosted service', 'restore-code': 'code restore needs the reference leader',
  'experimental-memory': 'no long-term memory service', 'no-memory': 'no long-term memory service',
  'background-wait-timeout': 'background tasks are managed by the harness',
  minimal: 'one layout only', fullscreen: 'one layout only', oauth: 'no account sign-in: BS uses your own API key',
  trust: 'folder trust is not needed: the sandbox confines every command', 'debug-file': 'logs go to BS_HOME/logs',
  'no-ask-user': 'the harness question tool is part of its tool set (deny it with --disallowed-tools)',
  'no-wait-for-background': 'headless runs end when the turn ends', 'storage-mode': 'sessions are always stored locally',
  'client-identifier': 'BS identifies itself to the harness', 'hunk-tracker-mode': 'the harness tracks its own edits',
  terminal: 'shell commands always run through the harness sandbox', 'fs-read': 'file tools run inside the harness', 'fs-write': 'file tools run inside the harness',
  'todo-gate': 'the harness has no todo gate', installer: 'BS installs with install.sh or `bscode update`', 'log-sampling': 'no sampling log on this backend',
  'force-login': 'use `bscode login` to replace a key', 'memory-flush': 'no long-term memory service',
  'local-workspace-attach': 'remote workspaces are a hosted service', 'local-workspace-cwd': 'remote workspaces are a hosted service',
  'hub-url': 'no hosted hub: BS talks only to your model provider', reauth: 'no account sign-in: replace a key with `bscode login`', reauthenticate: 'no account sign-in: replace a key with `bscode login`',
  'agent-profile': 'named agent profiles are not available on this backend', 'plugin-dir': 'the harness plugins are fixed by BS (MCP servers: `bscode mcp add`)',
  'cli-chat-proxy-base-url': 'use `bscode providers add <name> --base-url <url>` for any OpenAI-compatible endpoint',
  bind: 'BS opens no listening socket', secret: 'BS opens no listening socket', remote: 'no remote attach: BS opens no listening socket',
  'no-exit-on-disconnect': 'no remote attach on this backend', 'relay-on-demand': 'no relay on this backend', debug: 'logs always go to BS_HOME/logs (secrets redacted)',
};
/** B37: the exact flag that turned always-approve on for this run (`--yolo`, `--permission-mode always-approve`, ...), for the banner. */
const alwaysApproveRaw: { bool?: string; mode?: string } = {};
function parse(argv: string[]): Args {
  const sub = SUBS.has(argv[0] ?? '') ? argv[0] : undefined;
  const alias: Record<string, string> = { m: 'model', p: 'print', r: 'resume', c: 'continue', w: 'worktree', v: 'version', h: 'help', i: 'image', C: 'cwd', n: 'limit', f: 'force', y: 'yes', e: 'effort',
    single: 'print', yolo: 'always-approve', 'dangerously-skip-permissions': 'always-approve', effort: 'reasoning-effort', 'append-system-prompt': 'rules', allowedTools: 'allow', disallowedTools: 'deny', 'allowed-tools': 'allow', mode: 'permission-mode', to: 'version', ref: 'worktree-ref', };
  if (sub === 'mcp') Object.assign(alias, { t: 'transport', s: 'scope', e: 'env', H: 'header' });
  if (sub === 'export') Object.assign(alias, { c: 'clipboard', o: 'output' });
  const bool = new Set(['print', 'dry-run', 'credits', 'status', 'help', 'ascii', 'live', 'json', 'agents-skills', 'check', 'force', 'vision', 'project', 'no-validate', 'yes', 'continue', 'always-approve', 'tool-network', 'no-plan', 'disable-web-search', 'no-alt-screen', 'no-mouse',
    'clipboard', 'all', 'verify', 'no-auto-update', 'no-ask-user', 'no-wait-for-background', 'terminal', 'fs-read', 'fs-write', 'todo-gate', 'log-sampling', 'force-login', 'memory-flush', 'alpha', 'stable', 'import-env', 'oauth', 'device-auth', 'keep-branch', 'debug', 'minimal', 'fullscreen', 'no-leader', 'leader', 'verbatim', 'include-partial-messages', 'no-subagents', 'experimental-memory', 'no-memory', 'trust', 'fork-session', 'restore-code', 'none', 'allow-declines', 'no-key']);
  if (sub !== 'update') bool.add('version');
  const optional = new Set(['resume', 'worktree']);
  const repeat = new Set(['image', 'allow', 'deny', 'env', 'header', 'tools', 'disallowed-tools']);
  const flags: Record<string, FlagVal> = {};
  const images: string[] = [];
  const rest: string[] = [];
  for (let i = sub ? 1 : 0; i < argv.length; i++) {
    const a = argv[i];
    if (a === '--') { rest.push(...argv.slice(i + 1)); break; }
    let name: string | undefined;
    let val: string | undefined;
    if (a.startsWith('--')) { [name, val] = a.slice(2).split(/=(.*)/s, 2) as [string, string | undefined]; }
    else if (/^-[a-zA-Z](=.*)?$/.test(a)) { name = a[1]; val = a.length > 2 ? a.slice(3) : undefined; }
    if (!name) { rest.push(a); continue; }
    const typed = name;
    name = alias[name] ?? name;
    name = alias[name] ?? name;
    if (bool.has(name)) {
      flags[name] = val === undefined ? true : !/^(0|false|no|off)$/i.test(val);
      if (!sub && name === 'always-approve' && flags[name]) alwaysApproveRaw.bool = `--${typed}`;
      continue;
    }
    if (optional.has(name)) {
      if (val === undefined && name === 'resume' && argv[i + 1] !== undefined && !argv[i + 1].startsWith('-')) val = argv[++i];
      flags[name] = val ?? true; continue;
    }
    if (val === undefined) val = argv[++i];
    if (val === undefined) die(`missing value for --${name}`);
    if (name === 'image') { images.push(val); continue; }
    if (repeat.has(name)) { flags[name] = [...((flags[name] as string[]) ?? []), ...(name === 'tools' || name === 'disallowed-tools' ? val.split(',').map((x) => x.trim()).filter(Boolean) : [val])]; continue; }
    flags[name] = val;
    if (!sub && name === 'permission-mode' && resolveModeId(val) === 'always-approve') alwaysApproveRaw.mode = `--${typed} ${val}`;
  }
  if (!sub) {
    const known = new Set([...TOP_FLAGS.map((x) => x.replace(/^-+/, '')), ...Object.values(alias), 'base-url', 'no-auto-update', 'debug', 'ascii', 'live', 'json', 'vision', 'project']);
    for (const k of Object.keys(flags)) if (!known.has(k) && !UNSUPPORTED_FLAGS[k]) die(`unknown option --${k} (see \`${COMMAND} --help\`)`);
  }
  return { sub, flags, rest, images };
}

function checkNode(): void {
  const [maj, min] = process.versions.node.split('.').map(Number);
  if (maj < 22 || (maj === 22 && min < 19)) die(`Node ${process.versions.node} is too old; ${NAME} needs Node >= 22.19 (the agent backend requires it).`);
}

const KNOWN_TOOLS = ['Bash', 'Read', 'Write', 'Edit', 'Grep', 'Glob', 'WebFetch', 'WebSearch'];
function applyFlags(cfg: BsConfig, f: Args['flags']): BsConfig {
  for (const k of Object.keys(f)) if (UNSUPPORTED_FLAGS[k]) die(`--${k} is not available on this backend: ${UNSUPPORTED_FLAGS[k]}`);
  const s = (k: string) => (typeof f[k] === 'string' ? (f[k] as string) : undefined);
  if (f['no-auto-update']) process.env.BSCODE_NO_UPDATE_CHECK = '1';
  if (s('base-url')) cfg.providers = { ...cfg.providers, custom: { ...(cfg.providers.custom ?? { models: [] }), baseURL: s('base-url')! } };
  const prov = s('provider');
  if (prov) {
    if (prov === 'deepseek' && !cfg.providers.deepseek) {
      // DeepSeek runs through OpenRouter; no DeepSeek account needed.
      cfg.provider = 'openrouter';
      if (!s('model')) cfg.model = 'deepseek/deepseek-v4-flash';
    } else {
      if (prov !== 'openrouter' && !cfg.providers[prov]) die(`unknown provider ${prov}; known: openrouter${Object.keys(cfg.providers).map((p) => ', ' + p).join('')} (add one with \`${COMMAND} providers add\`)`);
      cfg.provider = prov as ProviderId;
      if (!s('model') && prov !== 'openrouter') cfg.model = cfg.providers[prov].models[0] ?? cfg.model;
    }
  }
  const model = s('model');
  if (model) {
    // B33: -m provider:model selects the provider, exactly as /model does; the prefix is never sent as part of the id.
    const t = splitModelRef(model, cfg);
    if (t.provider) {
      if (!t.model) die(`-m ${model}: no model id after the provider`);
      if (prov && cfg.provider !== t.provider) die(`-m ${model} names provider ${t.provider} but --provider ${prov} was given; drop one of them`);
      cfg.provider = t.provider;
    }
    cfg.model = t.model;
    if (cfg.provider === 'openrouter' && /^deepseek-/.test(model)) cfg.model = `deepseek/${model}`;
    // B38: never route an OpenRouter-looking id to a saved BYO server silently. Only a bare -m (no prefix, no --provider)
    // on a BYO provider whose known models don't include it is flagged; headless refuses, the TUI warns.
    const pc = cfg.providers[cfg.provider];
    if (!t.provider && !prov && cfg.provider !== 'openrouter' && pc && t.model.includes('/') && !pc.models.includes(t.model) && !(pc.fallbackModels ?? []).includes(t.model)) {
      const msg = `-m ${model}: the active provider is ${cfg.provider} (${pc.baseURL}), which does not list this model, and the id looks like an OpenRouter id. `
        + `Use \`-m openrouter:${t.model}\` or \`--provider openrouter\` for OpenRouter, or \`-m ${cfg.provider}:${t.model}\` (or \`--provider ${cfg.provider}\`) to send it to ${cfg.provider}.`;
      Object.defineProperty(cfg, 'byoRouteRisk', { value: msg, enumerable: false, configurable: true });
    }
  }
  const pm = s('permission-mode');
  if (pm) { const id = resolveModeId(pm); if (!id) die(`unknown permission mode ${pm} (plan | default | auto | dont-ask | always-approve)`); cfg.mode = id; }
  if (f['always-approve']) cfg.mode = 'always-approve';
  // S2: only a flag on this run is consent to always-approve. A saved one (config, env, project file)
  // starts in ask; the TUI asks to switch (No preselected) and headless runs refuse.
  const flagged = !!f['always-approve'] || (!!pm && resolveModeId(pm) === 'always-approve');
  if (cfg.mode === 'always-approve') {
    // B37: --always-approve wins over --permission-mode (it is applied last above), so name it when both were given.
    const used = f['always-approve'] ? alwaysApproveRaw.bool ?? '--always-approve' : alwaysApproveRaw.mode ?? `--permission-mode ${pm}`;
    if (flagged) Object.defineProperty(cfg, 'alwaysApproveFlag', { value: used, enumerable: false, configurable: true });
    else { Object.defineProperty(cfg, 'alwaysApproveSaved', { value: alwaysApproveSource(cfg), enumerable: false, configurable: true }); cfg.mode = 'ask'; }
  }
  if (f['no-plan'] && cfg.mode === 'plan') die('--no-plan conflicts with plan mode');
  const hm = s('harness-mode');
  if (hm) { if (hm !== 'ptc' && hm !== 'standard') die('unknown harness mode ' + hm + ' (ptc | standard)'); cfg.harnessMode = hm; }
  const tm = s('team');
  if (tm) { if (!/^(on|off|true|false|1|0)$/i.test(tm)) die('--team takes on or off'); cfg.team = truthy(tm); }
  const sb = s('sandbox');
  if (sb) { const r = sb === 'default' ? '' : resolveSandbox(sb); if (r === undefined) die(`unknown sandbox ${sb} (workspace | read-only | strict | off)`); cfg.sandbox = r; }
  if (f['tool-network']) cfg.toolNetwork = true;
  const variant = s('variant');
  if (variant !== undefined) { try { cfg.modelVariant = parseVariant(variant); } catch (e) { die((e as Error).message); } }
  const eff = s('reasoning-effort');
  if (eff) { const r = resolveEffort(eff); if (!EFFORTS.includes(r)) die(`unknown reasoning effort ${eff} (default | ${EFFORTS.filter(Boolean).join(' | ')})`); cfg.effort = r; }
  const rules = s('rules');
  if (rules) cfg.rules = [cfg.rules, rules].filter(Boolean).join('\n');
  const allow = (f.allow as string[] | undefined) ?? [];
  const deny = [...((f.deny as string[] | undefined) ?? []), ...((f['disallowed-tools'] as string[] | undefined) ?? [])];
  const only = (f.tools as string[] | undefined) ?? [];
  if (only.length) {
    const want = new Set(only.map((t) => t.toLowerCase()));
    for (const t of KNOWN_TOOLS) if (!want.has(t.toLowerCase())) deny.push(t);
  }
  if (allow.length || deny.length) cfg.permissions = { allow: [...cfg.permissions.allow, ...allow], deny: [...cfg.permissions.deny, ...deny] };
  if (f['disable-web-search']) cfg.webTools = false;
  if (f['agents-skills']) cfg.agentsSkills = true;
  if (cfg.provider !== 'openrouter') {
    const pc = cfg.providers[cfg.provider];
    if (!pc?.native && !pc?.baseURL) die(`provider ${cfg.provider} has no base URL (\`${COMMAND} providers add ${cfg.provider} --base-url <url>\`)`);
    if (!pc.models.includes(cfg.model)) cfg.providers = { ...cfg.providers, [cfg.provider]: { ...pc, models: [...pc.models, cfg.model] } };
  }
  return cfg;
}

/** Where a saved always-approve came from: env, else the user config. */
function alwaysApproveSource(cfg: BsConfig): string {
  const env = process.env.BS_PERMISSION_MODE ? 'BS_PERMISSION_MODE' : process.env.BS_MODE ? 'BS_MODE' : '';
  if (env && resolveModeId(process.env[env]!) === 'always-approve') return `env ${env}`;
  // (A project file cannot set the mode: it is reported as "not a project setting" and ignored.)
  return `${paths.config.replace(homedir(), '~')} (permission_mode)`;
}
export const alwaysApproveSaved = (cfg: BsConfig): string | undefined => (cfg as { alwaysApproveSaved?: string }).alwaysApproveSaved;
/** The flag that turned always-approve on for this run (B37), or undefined when none did. */
export const alwaysApproveFlag = (cfg: BsConfig): string | undefined => (cfg as { alwaysApproveFlag?: string }).alwaysApproveFlag;
/** The S2 banner, naming the flag actually used (B37). */
export const yoloBanner = (flag: string): string => `⚠  ALWAYS-APPROVE (${flag}): commands run UNSANDBOXED and nothing asks before acting  ⚠`;

async function readStdin(): Promise<string> {
  if (process.stdin.isTTY) return '';
  const chunks: Buffer[] = [];
  for await (const c of process.stdin) chunks.push(c as Buffer);
  return Buffer.concat(chunks).toString('utf8');
}

async function readSecret(prompt: string): Promise<string> {
  if (!process.stdin.isTTY) return (await readStdin()).trim();
  process.stderr.write(prompt);
  return new Promise((res) => {
    const stdin = process.stdin;
    stdin.setRawMode(true); stdin.resume();
    let buf = '';
    const onData = (d: Buffer) => {
      for (const ch of d.toString('utf8')) {
        if (ch === '\r' || ch === '\n') { stdin.setRawMode(false); stdin.pause(); stdin.off('data', onData); process.stderr.write('\n'); return res(buf.trim()); }
        if (ch === '\u0003') { process.stderr.write('\n'); process.exit(130); }
        if (ch === '\u007f') buf = buf.slice(0, -1); else buf += ch;
      }
    };
    stdin.on('data', onData);
  });
}

const KEY_PAGE = 'https://openrouter.ai/keys';

/**
 * Make sure an OpenRouter key exists before a session starts. On a terminal: a one-step masked
 * paste, validated against OpenRouter, saved 0600. Without a terminal: a friendly error.
 */
async function ensureOpenRouterKey(cfg: BsConfig): Promise<void> {
  if (cfg.provider !== 'openrouter' && resolveKey(cfg.provider, cfg).source !== 'none') return;
  if (cfg.provider !== 'openrouter' && providerNeedsKey(cfg.provider, cfg)) die(missingKeyMessage(cfg.provider, cfg));
  if (resolveKey('openrouter', cfg).source !== 'none') return;
  if (!process.stdin.isTTY || !process.stderr.isTTY) {
    const inEnv = findEnvKeys(cfg, process.cwd()).filter((h) => h.provider === 'openrouter');
    const envHint = inEnv.length ? `\n  (an OpenRouter key in ${inEnv[0].file} is not used on its own; import it with \`${COMMAND} login --import-env\`)` : '';
    die(`no OpenRouter key yet. Get a free one at ${KEY_PAGE}, then either\n  export OPENROUTER_API_KEY=...   or   ${COMMAND} login${envHint}`);
  }
  process.stderr.write(`\n${NAME} needs one thing: an OpenRouter API key (free models need no credit).\nGet one at ${KEY_PAGE} and paste it below. It is saved to ${paths.keys.replace(homedir(), '~')} (mode 0600) and sent only to openrouter.ai.\n\n`);
  for (let attempt = 0; attempt < 3; attempt++) {
    const key = await readSecret('OpenRouter key (hidden): ');
    if (!key) die('no key entered');
    if (!looksLikeOpenRouterKey(key)) process.stderr.write('  that does not look like an OpenRouter key (they start with sk-or-); checking anyway…\n');
    const chk = await validateOpenRouterKey(key);
    if (chk.ok) {
      saveKey('openrouter', key);
      process.stderr.write(`  key ok${chk.freeTier ? ' (free tier)' : ''} · saved to ${paths.keys.replace(homedir(), '~')} (0600)\n\n`);
      return;
    }
    if (chk.status === undefined) { saveKey('openrouter', key); process.stderr.write(`  ${chk.error}; saved the key without checking.\n\n`); return; }
    process.stderr.write(`  ${chk.error}. Try again.\n`);
  }
  die('no valid OpenRouter key');
}

function knownProviders(cfg: BsConfig): string[] { return ['openrouter', ...Object.keys(cfg.providers)]; }

async function cmdKeys(rest: string[], f: Args['flags']): Promise<void> {
  const [sub = 'list', prov] = rest;
  const cfg = loadConfig();
  if (sub === 'list') {
    for (const p of knownProviders(cfg)) {
      const k = resolveKey(p, cfg);
      const where = k.source === 'env' ? `env ${k.envName}` : k.source === 'file' ? paths.keys.replace(homedir(), '~') : k.source === 'not-needed' ? 'no key needed (local)' : `not set (env ${keyEnvFor(p, cfg).join(' or ')})`;
      console.log(`${p.padEnd(12)} ${(k.value ? maskKey(k.value) : k.source === 'not-needed' ? '-' : '(not set)').padEnd(10)} ${where}`);
    }
    return;
  }
  const name = prov === 'deepseek' && !cfg.providers.deepseek ? undefined : prov;
  if (!name || !knownProviders(cfg).includes(name)) die(`usage: ${COMMAND} keys ${sub} <${knownProviders(cfg).join('|')}>${prov === 'deepseek' ? `\nDeepSeek models run through your OpenRouter key; for a direct DeepSeek key run \`${COMMAND} providers add deepseek\`` : ''}`);
  if (sub === 'set') {
    const key = await readSecret(`${name} API key (input hidden): `);
    if (!key) die('empty key');
    if (name === 'openrouter' && !f['no-validate']) {
      const chk = await validateOpenRouterKey(key);
      if (!chk.ok && chk.status !== undefined) die(`${chk.error}; not saved (use --no-validate to save anyway)`);
      if (!chk.ok) process.stderr.write(`warning: ${chk.error}; saving without checking\n`);
    }
    saveKey(name, key);
    console.log(`saved ${name} key to ${paths.keys.replace(homedir(), '~')} (mode 0600)`);
  } else if (sub === 'unset') {
    saveKey(name, undefined);
    console.log(`removed ${name} key from ${paths.keys.replace(homedir(), '~')}`);
  } else die(`unknown keys subcommand ${sub}`);
}

async function cmdProviders(rest: string[], f: Args['flags']): Promise<void> {
  const [sub = 'list', name] = rest;
  const cfg = loadConfig();
  if (sub === 'list') {
    console.log(`${'openrouter'.padEnd(12)} ${OPENROUTER_BASE.padEnd(40)} key ${resolveKey('openrouter', cfg).source}${cfg.provider === 'openrouter' ? '  (active)' : ''}`);
    for (const [n, pc] of Object.entries(cfg.providers)) { const k = resolveKey(n, cfg); console.log(`${n.padEnd(12)} ${(pc.native ? '(harness route)' : pc.baseURL).padEnd(40)} key ${k.source === 'env' ? `env ${k.envName}` : k.source === 'none' ? `none (env ${keyEnvFor(n, cfg).join(' or ')})` : k.source} · ${pc.models.length} models${cfg.provider === n ? '  (active)' : ''}`); }
    console.log(`\npresets: ${PRESETS.map((p) => p.id).join(', ')} · or any OpenAI-compatible URL: ${COMMAND} providers add <name> --base-url <url>`);
    return;
  }
  if (sub === 'detect') {
    const found = await detectProviders(process.env, true);
    if (!found.length) console.log('nothing detected (no OPENAI/GROQ/TOGETHER/DEEPSEEK key in env, no Ollama or LM Studio on localhost)');
    for (const d of found) console.log(`${d.preset.id.padEnd(10)} ${d.reason.padEnd(32)} ${cfg.providers[d.preset.id] ? 'added' : `add: ${COMMAND} providers add ${d.preset.id}`}`);
    console.log(`anthropic: Claude models run through OpenRouter: ${COMMAND} config set openrouterModels anthropic/claude-sonnet-4.5`);
    return;
  }
  if (sub === 'add') {
    if (!name) die(`usage: ${COMMAND} providers add <name|preset> [--base-url <url>] [--models a,b] [--vision-models a,b] [--key-env NAME] [--no-key]`);
    if (name === 'anthropic') die(`Anthropic models run through OpenRouter with your one key: ${COMMAND} config set openrouterModels anthropic/claude-sonnet-4.5`);
    if (!validProviderName(name)) die(`bad provider name ${name} (lowercase letters, digits, dashes)`);
    const pr = preset(name);
    const baseURL = typeof f['base-url'] === 'string' ? f['base-url'] : pr?.baseURL;
    if (!baseURL) die(`${name} is not a preset (${PRESETS.filter((p) => !p.viaOpenRouter).map((p) => p.id).join(', ')}); pass --base-url <OpenAI-compatible URL>`);
    try { const u = new URL(baseURL); if (!/^https?:$/.test(u.protocol)) throw new Error(); if (u.protocol === 'http:' && !/^(localhost|127\.|\[::1\])/.test(u.host)) process.stderr.write('warning: plain http to a remote host sends your key unencrypted\n'); } catch { die(`bad URL ${baseURL}`); }
    const noKey = !!pr?.noKey || !!f['no-key'];
    const keyEnv = typeof f['key-env'] === 'string' ? f['key-env'].trim() : undefined;
    if (keyEnv !== undefined && !/^[A-Za-z_][A-Za-z0-9_]*$/.test(keyEnv)) die(`bad --key-env value: give an environment variable name, e.g. --key-env MY_API_KEY (never the key itself)`);
    let key = resolveKey(name, { ...cfg, providers: { ...cfg.providers, [name]: { baseURL, models: [], preset: pr?.id, noKey, ...(keyEnv ? { keyEnv } : {}) } } }).value;
    if (!key && !noKey && process.stdin.isTTY && !f.yes) {
      key = await readSecret(`${name} API key (hidden, Enter to skip): `) || undefined;
      if (key) saveKey(name, key);
    }
    let models = typeof f.models === 'string' ? f.models.split(',').map((m) => m.trim()).filter(Boolean) : [];
    if (!models.length) {
      try { models = (await listEndpointModels(baseURL, key)).slice(0, 200); console.log(`found ${models.length} models at ${new URL(baseURL).host}`); }
      catch (e) { process.stderr.write(`could not list models (${(e as Error).message}); add some with --models a,b\n`); }
    }
    const vision = typeof f['vision-models'] === 'string' ? f['vision-models'].split(',').map((m) => m.trim()).filter(Boolean) : [];
    for (const v of vision) if (!models.includes(v)) models.push(v);
    cfg.providers[name] = { baseURL, models, ...(vision.length ? { vision } : {}), ...(pr ? { preset: pr.id } : {}), ...(noKey ? { noKey } : {}), ...(keyEnv ? { keyEnv } : {}) };
    saveConfig(cfg);
    console.log(`added ${name} (${baseURL})${noKey ? ' · no key needed' : key ? ` · key set${keyEnv && process.env[keyEnv]?.trim() ? ` (from env ${keyEnv})` : ''}` : ` · set a key: ${COMMAND} login ${name} (or env ${keyEnv ?? bsKeyEnv(name)})`}`);
    if (models.length) console.log(`use it: ${COMMAND} --provider ${name} --model ${models[0]}`);
    return;
  }
  if (sub === 'vision' || sub === 'reasoning') {
    // Mark which of a provider's models accept images / take a reasoning effort (BS cannot ask an arbitrary endpoint).
    const what = sub === 'vision' ? 'vision' : 'reasoning';
    const pc = name ? cfg.providers[name] : undefined;
    if (!name || !pc) die(`usage: ${COMMAND} providers ${what} <${Object.keys(cfg.providers).join('|') || 'provider'}> [model,model | --none]`);
    const ids = rest[2];
    let levels: string[] | undefined;
    if (typeof f.levels === 'string') {
      if (what !== 'reasoning') die('--levels goes with providers reasoning');
      if (!ids) die(`usage: ${COMMAND} providers reasoning ${name} <model,model> --levels low,medium,high`);
      levels = f.levels.split(',').map((x) => resolveEffort(x)).filter(Boolean);
      const bad = levels.filter((l) => l === 'off' || !EFFORTS.includes(l));
      if (bad.length || !levels.length) die(`--levels takes effort names the endpoint accepts as reasoning_effort: ${EFFORTS.filter((e) => e && e !== 'off').join(', ')} (not ${bad.join(', ') || 'an empty list'}; "off" is sent as no effort)`);
    }
    if (f.none) {
      delete pc[what];
      if (what === 'reasoning') delete pc.reasoningLevels;
    } else if (ids) {
      const list = ids.split(',').map((m) => m.trim()).filter(Boolean);
      pc[what] = what === 'reasoning' ? [...new Set([...(pc.reasoning ?? []), ...list])] : list;
      for (const v of list) if (!pc.models.includes(v)) pc.models.push(v);
      if (what === 'reasoning') {
        const lv: Record<string, string[]> = { ...(pc.reasoningLevels ?? {}) };
        for (const m of list) { if (levels) lv[m] = levels; else delete lv[m]; }
        if (Object.keys(lv).length) pc.reasoningLevels = lv; else delete pc.reasoningLevels;
      }
    }
    if (f.none || ids) saveConfig(cfg);
    const list = pc[what];
    const shown = what === 'reasoning' ? list?.map((m) => `${m} (${reasoningFor(name, m, cfg).levels.join('|')}${pc.reasoningLevels?.[m] ? '' : ', OpenAI-style default'})`) : list;
    console.log(`${name} ${what} models: ${shown?.length ? shown.join(', ') : 'none marked'}${list?.length ? '' : ` · mark some: ${COMMAND} providers ${what} ${name} <model,model>${what === 'reasoning' ? ' [--levels low,medium,high]' : ''}`}`);
    return;
  }
  if (sub === 'remove') {
    if (!name || !cfg.providers[name]) die(`no provider ${name ?? ''}`);
    delete cfg.providers[name];
    if (cfg.provider === name) { cfg.provider = 'openrouter'; cfg.model = DEFAULT_FREE_CHAIN[0]; }
    saveConfig(cfg); saveKey(name, undefined);
    console.log(`removed ${name} and its stored key`);
    return;
  }
  if (sub === 'use') {
    if (!name || !knownProviders(cfg).includes(name)) die(`usage: ${COMMAND} providers use <${knownProviders(cfg).join('|')}> [--model id]`);
    cfg.provider = name;
    cfg.model = typeof f.model === 'string' ? f.model : name === 'openrouter' ? DEFAULT_FREE_CHAIN[0] : cfg.providers[name].models[0] ?? cfg.model;
    saveConfig(cfg);
    console.log(`active: ${name} · ${cfg.model}`);
    return;
  }
  die(`unknown providers subcommand ${sub}`);
}

async function cmdUpdate(f: Args['flags']): Promise<void> {
  if (f.verify) { process.exitCode = await verifyInstall({ manifest: typeof f.manifest === 'string' ? f.manifest : undefined, json: !!f.json }); return; }
  const cfg = loadConfig();
  let ch = typeof f.channel === 'string' ? f.channel : f.alpha ? 'beta' : f.stable ? 'stable' : undefined;
  if (ch === 'alpha') ch = 'beta';
  if (ch && ch !== 'stable' && ch !== 'beta') die('channel must be stable or beta (--alpha selects beta)');
  if (ch && ch !== cfg.updateChannel) { cfg.updateChannel = ch as Channel; saveConfig(cfg); }
  // --json is a status report (like --check), never an install.
  const to = typeof f.version === 'string' ? f.version.replace(/^v/, '') : undefined;
  process.exitCode = await runUpdate(cfg, { check: !!f.check || !!f.json, json: !!f.json, force: !!f.force, version: to, channel: ch as Channel | undefined });
}

async function cmdModels(f: Args['flags']): Promise<void> {
  if (f.check) {
    // Compare the built-in list (and the default free chain) with OpenRouter's live /models (public, no key sent).
    const live = await fetchOpenRouterModels();
    const bad = curatedProblems(live, DEFAULT_FREE_CHAIN);
    const fresh = live.filter((m) => m.free && m.tools && !OPENROUTER_CURATED.some((c) => c.id === m.id));
    console.log(`checked ${OPENROUTER_CURATED.length} built-in OpenRouter models + ${DEFAULT_FREE_CHAIN.length} default-chain ids against ${live.length} live models`);
    if (!bad.length) console.log('ok: every built-in id is live with tool calling');
    for (const b of bad) console.log(`NO  ${b.id}: ${b.problem}`);
    if (fresh.length) console.log(`live free models with tools not built in (add with \`${COMMAND} config set openrouter_models <id,…>\`):\n${fresh.map((m) => `  ${m.id}`).join('\n')}`);
    process.exitCode = bad.length ? 1 : 0;
    return;
  }
  if (f.live) {
    const list = (await fetchOpenRouterModels()).filter((m) => (f.vision ? m.vision : true) && (m.free || m.id.startsWith('deepseek/')));
    for (const m of list) console.log(`${m.id.padEnd(52)} ${String(Math.round(m.context / 1000)).padStart(5)}k ${m.vision ? 'vision' : '      '} ${m.tools ? 'tools' : '     '} ${m.free ? 'free' : 'paid'}  ${shortLabel(specFromOpenRouter(m.reasoning)) || 'no reasoning'}`);
    return;
  }
  const cfg = applyFlags(effectiveConfig(), f);
  await ensureReasoningData(cfg);
  for (const p of knownProviders(cfg)) {
    const list = modelsFor(p, cfg);
    if (!list.length) continue;
    console.log(`${p}:`);
    for (const m of list) console.log(`  ${m.id === cfg.model && p === cfg.provider ? '*' : ' '} ${m.id.padEnd(48)} ${String(Math.round(m.contextWindow / 1000)).padStart(5)}k ${isVisionModel(p, m.id, cfg) ? 'vision' : '      '} ${[reasoningLabel(p, m.id, cfg), m.paid ? 'paid' : ''].filter(Boolean).join(' · ')}`);
  }
  const wire = wireModel(cfg.provider, cfg.model, cfg.modelVariant);
  console.log(`\nselected: ${formatTarget({ provider: cfg.provider, model: wire }, '')}${variantSkipped(cfg.provider, cfg.model, cfg.modelVariant) ? ` (${variantSkipped(cfg.provider, cfg.model, cfg.modelVariant)})` : ''}`);
  console.log(`fallback on 429/unavailable: ${describeFallback(cfg)}`);
  console.log(`reasoning: ${cfg.model} ${describeSpec(reasoningFor(cfg.provider, cfg.model, cfg))}; ${effortLine(cfg)}`);
  const sup = imageSupport(cfg.provider, cfg.model, cfg);
  console.log(`images: ${sup === 'yes' ? `${cfg.model} takes images` : `${cfg.model} ${sup === 'no' ? 'takes no images' : 'is not confirmed to take images'}; ${cfg.visionModel ? `headless runs use your vision_model ${cfg.visionModel} (with a notice), the TUI asks` : 'headless runs fail, the TUI asks'}`}`);
  console.log(`subagents:\n${describePlan(subagentPlan(cfg)).map((l) => `  ${l}`).join('\n')}`);
}

async function cmdDoctor(f: Args['flags']): Promise<void> {
  const cfg = effectiveConfig();
  await ensureReasoningData(cfg);
  const rows: { ok: boolean; warn: boolean; text: string }[] = [];
  let bad = 0;
  const line = (good: boolean, text: string, warnOnly = false) => { if (!good && !warnOnly) bad++; rows.push({ ok: good, warn: !good && warnOnly, text }); if (!f.json) console.log(`${good ? 'ok  ' : warnOnly ? 'warn' : 'NO  '} ${text}`); };
  const [maj, min] = process.versions.node.split('.').map(Number);
  line(maj > 22 || (maj === 22 && min >= 19), `node ${process.versions.node} (needs >= 22.19)`);
  const short = (p: string) => p.replace(homedir(), '~');
  line(harnessInstalled(), `agent backend ${harnessInstalled() ? short(dshBin()) : 'missing: run npm install'}`);
  const perm = (p: string) => statSync(p).mode & 0o777;
  line(existsSync(paths.home) && (perm(paths.home) & 0o077) === 0, `BS_HOME ${short(paths.home)} mode ${existsSync(paths.home) ? perm(paths.home).toString(8) : '-'}`);
  for (const p of [paths.keys, paths.config]) if (existsSync(p)) line((perm(p) & 0o077) === 0, `${short(p)} mode ${perm(p).toString(8)}`);
  const or = resolveKey('openrouter', cfg);
  line(or.source !== 'none', `openrouter key ${or.source === 'none' ? `missing: get one at ${KEY_PAGE}, then \`${COMMAND} login\` (or just run ${COMMAND})` : `from ${or.source === 'env' ? `env ${or.envName}` : or.source === 'harness' ? 'the harness app' : 'keys file'}`}`);
  if (or.value && process.env.BS_DOCTOR_OFFLINE !== '1') {
    const chk = await validateOpenRouterKey(or.value);
    line(chk.ok, `openrouter key check: ${chk.ok ? `valid${chk.freeTier ? ' (free tier)' : ''}` : chk.error}`, chk.status === undefined);
  }
  if (cfg.provider !== 'openrouter') {
    const k = resolveKey(cfg.provider, cfg);
    line(k.source !== 'none', `${cfg.provider} key ${k.source === 'none' ? 'missing' : k.source}`);
  }
  for (const n of Object.keys(cfg.providers)) if (n !== cfg.provider) { const k = resolveKey(n, cfg); line(k.source !== 'none', `extra provider ${n}: key ${k.source}`, true); }
  line(true, `privacy: harness telemetry off · ${DISABLED_PLUGINS.length} phone-home/vendor plugins disabled · web tools ${webToolsWanted(cfg) ? webStatus(cfg, resolveKey('openrouter', cfg).source !== 'none') : `off (${WEB_PLUGINS.length} plugins disabled)`}`);
  line(true, `keys reach the harness over a private pipe; tool subprocesses get no *KEY*/*TOKEN*/*SECRET* env`);
  const bw = ['/usr/bin/bwrap', '/bin/bwrap', '/usr/local/bin/bwrap'].some((p) => existsSync(p));
  const mode = getMode(cfg.mode);
  const preset = presetFor(mode, cfg.sandbox);
  line(process.platform !== 'linux' || bw, `sandbox: ${process.platform === 'darwin' ? 'seatbelt' : bw ? 'bubblewrap (landlock fallback)' : 'bubblewrap not found (landlock fallback; install bubblewrap)'} · mode ${mode.id} → ${preset}${preset === 'danger-full-access' ? ' (UNSANDBOXED)' : ''}`, true);
  line(true, `tool network: ${preset === 'danger-full-access' ? 'unrestricted (always-approve)' : isStrict(cfg.sandbox) ? 'blocked (strict)' : cfg.toolNetwork ? 'ALLOWED (tool_network on)' : 'blocked for shell commands; approve one command at a time'}`);
  try {
    const br = await bridgeModule();
    line(true, `hidden from tools: ${br.hiddenPaths({ home: homedir(), bsHome: paths.home, cwd: process.cwd() }).length} paths (ssh, gnupg, cloud and gh credentials, browser profiles, BS keys/logs/sessions, .env outside the project)`);
  } catch (e) { line(false, `bridge plugin: ${(e as Error).message}`); }
  const envHits = findEnvKeys(cfg, process.cwd());
  if (envHits.length) line(true, `.env keys NOT used: ${envHits.map((h) => `${h.name} (${short(h.file)})`).join(', ')} · import: \`${COMMAND} login --import-env\``, true);
  if (installer() === 'npm-prefix') {
    const cached = cachedManifestPath(VERSION);
    if (existsSync(cached)) {
      const r = verifyTree(PACKAGE_ROOT, JSON.parse(readFileSync(cached, 'utf8')));
      line(r.ok, `install integrity: ${summarizeVerify(r)}`);
    } else line(true, `install integrity: no cached manifest; run \`${COMMAND} update --verify\``, true);
  } else line(true, `install integrity: ${installer()} (verify applies to release installs)`);
  line(true, `update: ${installer()} install · notice ${updateNoticeEnabled(cfg) ? `on (daily, channel ${channelOf(cfg)})` : 'off'} · \`${COMMAND} update --check\``);
  if (f.json) { console.log(JSON.stringify({ ok: !bad, problems: bad, checks: rows, provider: cfg.provider, model: cfg.model, permission_mode: cfg.mode, sandbox: preset, reasoning_effort: cfg.effort || 'default', reasoning: describeSpec(reasoningFor(cfg.provider, cfg.model, cfg)), reasoning_effort_sent: effortSent(cfg) || 'none', reasoning_effort_note: effortLine(cfg) }, null, 2)); if (bad) process.exitCode = 1; return; }
  console.log(`     provider=${cfg.provider} model=${cfg.model} vision=${imageSupport(cfg.provider, cfg.model, cfg)}${cfg.modelVariant ? ` variant=${cfg.modelVariant}` : ''} permission_mode=${cfg.mode} reasoning_effort=${cfg.effort || 'default'} (${effortLine(cfg)})`);
  console.log(`     skills: ${listSkills(process.cwd(), cfg.agentsSkills).length}${cfg.agentsSkills ? ' (incl. ~/.agents/skills)' : ''}`);
  console.log(bad ? `\n${bad} problem(s)` : '\nall good');
  if (bad) process.exitCode = 1;
}

type OutputFormat = 'plain' | 'json' | 'streaming-json';
/** The harness sandbox's own denial text for a write under the read-only preset (plan mode, --sandbox read-only). */
export const READ_ONLY_DENIED = /sandbox: [^\]]*denied under read-only mode/;
/** Keep a run that did any work. Say how to resume it. Only a run with no prompt and no tool call is removed. */
function noteSession(id: string | undefined): void {
  if (!id) return;
  if (dropEmptySession(id)) { process.stderr.write(`(nothing was done; session not saved)\n`); return; }
  process.stderr.write(`session saved · resume: ${COMMAND} --resume ${id}\n`);
}

async function headless(cfg: BsConfig, cwd: string, text: string, images: ImageAttachment[], resumeId: string | undefined, fmt: OutputFormat, failOnDeclineOff = false): Promise<number> {
  const h = new Harness(cfg, cwd);
  let lastWasText = false;
  let answer = '';
  let stepBreak = false;
  let lastMid: string | undefined;
  const declined: string[] = [];
  const toolTitles = new Map<string, string>();
  const toolTargets = new Map<string, string>();
  let readOnlyBlocked = false;
  const sandboxDeclined = new Set<string>();
  const edits = new EditTracker(cwd);
  const emit = (o: unknown) => process.stdout.write(JSON.stringify(o) + '\n');
  h.on('update', (u: any) => {
    if (fmt === 'streaming-json') emit({ type: 'update', session_id: h.sessionId, update: u });
    if (u.sessionUpdate === 'agent_thought_chunk') { if (answer) stepBreak = true; }
    else if (u.sessionUpdate === 'agent_message_chunk' && u.content?.type === 'text') {
      // Narration from separate steps (text, tool, text) or separate agent messages (another messageId, or a
      // thought in between) is kept apart instead of glued together; this text also goes into the guard-stop JSON.
      const mid = typeof u.messageId === 'string' ? u.messageId : undefined;
      if (mid && lastMid && mid !== lastMid) stepBreak = true;
      if (mid) lastMid = mid;
      const sep = stepBreak && answer && !/\s$/.test(answer) ? '\n\n' : '';
      stepBreak = false;
      answer += sep + u.content.text;
      if (fmt === 'plain') { process.stdout.write((sep ? '\n' : '') + u.content.text); lastWasText = true; }
    } else if (u.sessionUpdate === 'tool_call') {
      stepBreak = true;
      toolTitles.set(u.toolCallId, String(u.title ?? u.kind ?? 'tool'));
      { const ri = u.rawInput ?? {}; const t = ri.file_path ?? ri.path ?? ri.command; if (typeof t === 'string') toolTargets.set(u.toolCallId, t.slice(0, 200)); }
      edits.start(u.toolCallId, String(u.title ?? ''), u.rawInput);
      process.stderr.write(`${lastWasText ? '\n' : ''}\x1b[2m→ ${u.title ?? u.kind ?? 'tool'}\x1b[0m\n`); lastWasText = false;
    }
    if (u.sessionUpdate === 'tool_call_update' && (u.status === 'failed' || u.status === 'completed') && !sandboxDeclined.has(u.toolCallId)) {
      // A write the read-only sandbox (plan mode) refused is a declined call too: the run exits 3, not 0.
      // B35: a shell command "completes" with the denial in its stderr (`echo x > f`), so check completed ones too.
      const out = JSON.stringify([u.content ?? '', u.rawOutput ?? '']);
      if (READ_ONLY_DENIED.test(out)) {
        readOnlyBlocked = true;
        sandboxDeclined.add(u.toolCallId);
        declined.push(`read-only sandbox blocked ${toolTitles.get(u.toolCallId) ?? u.title ?? 'tool'}${toolTargets.get(u.toolCallId) ? ` ${toolTargets.get(u.toolCallId)}` : ''}`);
      }
    }
    if (u.sessionUpdate === 'tool_call_update' && u.status === 'failed') {
      edits.drop(u.toolCallId);
      const line = toolFailLine(u.title ?? toolTitles.get(u.toolCallId) ?? 'tool', u.content);
      if (line) process.stderr.write(`\x1b[31m${line}\x1b[0m\n`);
    }
    else if (u.sessionUpdate === 'tool_call_update' && u.status === 'completed') {
      const d = edits.finish(u.toolCallId);
      if (d) process.stderr.write(renderDiffText(d, !!process.stderr.isTTY) + '\n');
    }
  });
  h.on('notice', (t: string) => { process.stderr.write(`${lastWasText ? '\n' : ''}\x1b[33m! ${t}\x1b[0m\n`); lastWasText = false; });
  for (const im of images) process.stderr.write(`\x1b[2m+ image ${describeAttachment(im)}\x1b[0m\n`);
  h.on('retry', (r: { failed: string; next: string; cleanContext: boolean }) => {
    // Anything already printed came from the failed attempt; say so before the retried answer starts.
    process.stderr.write(`${lastWasText ? '\n' : ''}\x1b[33m--- ${r.failed} failed; output above (if any) is discarded${r.cleanContext ? ' and removed from context' : ''}; retrying on ${r.next} ---\x1b[0m\n`);
    answer = '';
    lastWasText = false;
  });
  h.on('plan-review', (r: { plan: string; resolve: (yes: boolean) => void }) => {
    // Headless cannot ask; print the plan and stay in plan mode (approve it in the TUI, or rerun with --permission-mode default).
    process.stderr.write(`${lastWasText ? '\n' : ''}\x1b[36m--- plan submitted for review (headless: staying in plan mode) ---\x1b[0m\n${r.plan.trim()}\n\x1b[36m---\x1b[0m\n`);
    lastWasText = false;
    r.resolve(false);
  });
  // Headless has nobody to approve a tool call: decline it, say why, and fail the run (exit 3) so scripts notice.
  // (declared before the update handler uses it)
  let netDeclined = false;
  h.on('permission', (ask: any) => {
    if (ask.askKind === 'network') netDeclined = true;
    const hint = ask.askKind === 'network' ? 'shell commands run offline; rerun with --tool-network or --allow "Bash(<command>)"'
      : ask.askKind === 'escalation' ? 'leaving the sandbox needs --always-approve'
      : ask.askKind === 'web' ? 'ASK mode asks before web search/fetch; rerun with --permission-mode auto or --allow "WebSearch" / --allow "WebFetch(<url>)"'
      : ask.askKind === 'edit' || ask.askKind === 'shell' ? `ASK mode asks before ${ask.askKind === 'edit' ? 'file edits' : 'shell commands'}; rerun with --permission-mode auto or --allow "<rule>"`
      : 'use --allow "<rule>" or --permission-mode auto';
    const what = ask.target ? `${ask.title} ${ask.target}` : String(ask.title ?? 'tool');
    declined.push(what);
    process.stderr.write(`${lastWasText ? '\n' : ''}\x1b[33m! declined "${what}": no approver in headless mode (${hint})\x1b[0m\n`);
    lastWasText = false;
    const rej = ask.options.find((o: any) => o.kind.startsWith('reject'));
    ask.resolve(rej?.optionId ?? null);
  });
  // dont-ask / plan decline without asking: still a decline, so the run exits 3 like any other.
  h.on('declined', (d: { label: string; title: string; target: string }) => { declined.push(`${d.label}: ${d.target}`); });
  const envHits = findEnvKeys(cfg, cwd);
  if (envHits.length) process.stderr.write(`\x1b[2m(${envHits.length} key(s) in .env files are not used; import with \`${COMMAND} login --import-env\`)\x1b[0m\n`);
  // Same once-a-day update notice as the TUI, on stderr, only for a person at a terminal.
  // Images: checked before the backend starts. Only the selected model, or a vision model the user
  // configured (announced on stderr); BS never picks one on its own.
  let vision: FallbackTarget | undefined;
  if (images.length) {
    const sup = await checkImageSupport(cfg.provider, cfg.model, cfg);
    if (sup !== 'yes') {
      const v = visionTarget(cfg);
      if (!v || imageSupport(v.provider, v.model, cfg) !== 'yes') {
        const msg = imageInputMessage(cfg, sup); // names an unusable vision_model itself (B26)
        if (fmt !== 'plain') emit({ type: 'error', session_id: null, error: msg, code: 'NO_IMAGE_INPUT' });
        process.stderr.write(`${COMMAND}: ${msg}\n`);
        return 4;
      }
      vision = v;
    }
  }
  const projectFile = projectFileOf(cfg);
  if (projectFile) process.stderr.write(`\x1b[2m(project settings from ${projectFile.replace(homedir(), '~')})\x1b[0m\n`);
  const skipped = variantSkipped(cfg.provider, cfg.model, cfg.modelVariant);
  if (skipped) process.stderr.write(`\x1b[2m(${skipped})\x1b[0m\n`);
  const notice = process.stderr.isTTY ? startupNotice(cfg).catch(() => undefined) : Promise.resolve(undefined);
  let completed = false;
  // Killed or timed out (SIGTERM from `timeout`, Ctrl+C, hangup): stop the backend and never leave a 0-turn session.
  let signalled: NodeJS.Signals | undefined;
  const onSignal = (sig: NodeJS.Signals) => {
    if (signalled) return; // a repeated signal (hangup reaches the group twice) must not kill the cleanup
    signalled = sig;
    void (async () => {
      process.stderr.write(`\n${COMMAND}: ${sig}; stopping\n`);
      if (fmt !== 'plain') emit({ type: 'error', session_id: h.sessionId ?? null, error: `interrupted by ${sig}`, code: 'INTERRUPTED', model: (h.lastUsed ?? h.requested)?.model ?? cfg.model });
      await h.cancel().catch(() => undefined);
      await h.stop().catch(() => undefined);
      if (!resumeId && !completed) noteSession(h.sessionId);
      process.exit(sig === 'SIGINT' ? 130 : sig === 'SIGHUP' ? 129 : 143);
    })();
  };
  const sigs: NodeJS.Signals[] = ['SIGINT', 'SIGTERM', 'SIGHUP'];
  for (const s of sigs) process.on(s, onSignal);
  try {
    await h.start(resumeId);
    const r = await h.prompt(text, images, { vision });
    // B23: a signal already printed the one final JSON line and is exiting; print nothing more.
    if (signalled) return await new Promise<number>(() => undefined);
    // B21: only a turn that ended normally counts; a guard stop (REPEATED_TOOL_CALL, MAX_STEPS) or a
    // cancel leaves no "0 turns" session behind.
    completed = r.stopReason === 'end_turn' && !h.guardStop;
    if (h.guardStop) {
      if (fmt !== 'plain') emit({ type: 'error', session_id: h.sessionId ?? null, error: h.guardStop.message, code: h.guardStop.code, model: (h.lastUsed ?? h.requested)?.model ?? cfg.model, requested_model: h.requested?.model ?? cfg.model, text: answer });
      process.stderr.write(`${COMMAND}: ${h.guardStop.message}\n`);
      return 1;
    }
    if (fmt === 'plain') process.stdout.write('\n');
    // The model that actually answered (a fallback or the one-turn vision model), not the selected one.
    const req = h.requested ?? { provider: cfg.provider, model: wireModel(cfg.provider, cfg.model, cfg.modelVariant) };
    const used = h.lastUsed ?? req;
    const fellBack = h.attempts.length > 0;
    if (fmt !== 'plain') emit({ type: 'result', session_id: h.sessionId, stop_reason: r.stopReason, model: used.model, ...(used.provider !== req.provider ? { provider: used.provider } : {}), requested_model: req.model, fallback: fellBack, ...(fellBack ? { attempts: h.attempts.map(({ provider, model, error, code }) => ({ provider, model, error, code })) } : {}), ...(vision ? { vision_model: used.model } : {}), ...(h.cfg.modelVariant && wireModel(h.cfg.provider, h.cfg.model, h.cfg.modelVariant) !== h.cfg.model ? { variant: h.cfg.modelVariant } : {}), permission_mode: h.cfg.mode, text: answer, ...(declined.length ? { declined } : {}) });
    const usedLabel = used.provider !== req.provider ? `${used.provider}:${used.model}` : used.model;
    process.stderr.write(`\x1b[2m[${NAME}] ${r.stopReason} · model ${usedLabel}${used.model !== req.model || used.provider !== req.provider ? ` (${vision ? 'image turn; selected' : 'fallback; requested'} ${req.model})` : ''} · session ${h.sessionId}\x1b[0m\n`);
    if (declined.length && !failOnDeclineOff) process.stderr.write(`${COMMAND}: ${declined.length} tool call(s) declined ${h.mode.permission === 'reject' || readOnlyBlocked ? `by ${h.mode.id} mode${readOnlyBlocked ? ' (read-only sandbox)' : ''}` : 'with no approver in headless mode'}; rerun with ${netDeclined ? '--tool-network, ' : ''}--allow "<rule>" or --permission-mode auto (exit 3; --allow-declines keeps exit 0)\n`);
    let timer: any;
    const line = await Promise.race([notice, new Promise<undefined>((r) => { timer = setTimeout(r, 1500); })]);
    clearTimeout(timer);
    if (line) process.stderr.write(`\x1b[33m${line}\x1b[0m\n`);
    if (r.stopReason !== 'end_turn') return 1;
    return declined.length && !failOnDeclineOff ? 3 : 0;
  } catch (err) {
    if (signalled) return 1; // the signal handler reports, cleans up and exits
    if (fmt !== 'plain') {
      const e = err as { code?: string; attempts?: Harness['attempts'] };
      const req = h.requested ?? { provider: cfg.provider, model: wireModel(cfg.provider, cfg.model, cfg.modelVariant) };
      // No turn completed: a new session is not saved, so there is no id to resume.
      emit({ type: 'error', session_id: h.sessionId ?? null, error: errorText(err), code: e.code ?? errorCode(errorText(err)), model: req.model, requested_model: req.model, ...(e.attempts?.length ? { attempts: e.attempts } : {}) });
    }
    process.stderr.write(`${COMMAND}: ${errorText(err)}\n`);
    return 1;
  } finally {
    for (const s of sigs) process.removeListener(s, onSignal);
    await h.stop();
    // A run that never completed a turn (e.g. every model 429'd) leaves no "0 turns" session behind.
    // Only when BS saw no turn complete: a completed turn's log may still be flushing.
    if (!resumeId && !completed) noteSession(h.sessionId);
  }
}

/** `bscode <sub> --help`: that subcommand's lines from HELP, no banner. */
export function subHelp(sub: string): string {
  const name = ({ provider: 'providers', v: 'version', 'disk-usage': 'du', about: 'credits' } as Record<string, string>)[sub] ?? sub;
  const block = HELP.slice(HELP.indexOf('Commands'), HELP.indexOf('\nOptions')).split('\n').slice(1);
  const out: string[] = [];
  let take = false;
  for (const line of block) {
    if (/^ {30,}\S/.test(line)) { if (take) out.push(' '.repeat(COMMAND.length + 1) + line); continue; }
    const parts = line.trim().split(' · ');
    const hit = parts.find((p) => p.split(/\s+/)[0] === name);
    take = !!hit;
    if (hit) out.push(`  ${COMMAND} ${parts.length > 1 ? hit : line.trim()}`);
  }
  if (!out.length) return `${NAME} ${VERSION}: no help for "${sub}"; \`${COMMAND} --help\` lists every command`;
  return `Usage\n${out.join('\n')}\n\nGlobal options (-m, --permission-mode, …): \`${COMMAND} --help\``;
}

/** -r/--resume [id|title] and -c/--continue → a session id (latest in this folder when no value). */
function resolveResume(flags: Args['flags'], cwd: string): string | undefined {
  const r = flags.resume;
  if (typeof r === 'string') {
    const { session: s, matches, how } = findSessionMatches(r);
    if (!s) die(`no session matches "${r}" (\`${COMMAND} sessions list\` or \`${COMMAND} sessions search <text>\`)`);
    if (matches.length > 1) process.stderr.write(`"${r}" matches ${matches.length} sessions by ${how}; resuming the newest: ${s.title || '(untitled)'} (${s.id.slice(0, 8)})\n`);
    else if (how !== 'id' && how !== 'id prefix') process.stderr.write(`resuming ${s.title || '(untitled)'} (${s.id.slice(0, 8)}), matched by ${how}\n`);
    return s.id;
  }
  if (r === true || flags.continue) {
    const s = listSessions({ cwd })[0];
    if (!s) die(`no saved session in ${cwd}`);
    return s.id;
  }
  return undefined;
}

/** No colour escapes on stderr when it is not a terminal (or NO_COLOR is set), unless FORCE_COLOR asks for them. */
function plainStderrWhenPiped(): void {
  const force = process.env.FORCE_COLOR && process.env.FORCE_COLOR !== '0';
  if (force || (process.stderr.isTTY && !process.env.NO_COLOR)) return;
  const write = process.stderr.write.bind(process.stderr) as (...a: unknown[]) => boolean;
  process.stderr.write = ((chunk: unknown, ...rest: unknown[]) => write(typeof chunk === 'string' ? chunk.replace(/\x1b\[[0-9;]*m/g, '') : chunk, ...rest)) as typeof process.stderr.write;
}

async function main(): Promise<void> {
  mark('cli.main');
  plainStderrWhenPiped();
  const { sub, flags, rest, images: imageArgs } = parse(process.argv.slice(2));
  if (flags.help) { console.log(sub ? subHelp(sub) : LOGO.join('\n') + '\n\n' + HELP); return; }
  if (flags.version && !sub) { console.log(`${NAME} ${VERSION}`); return; }
  if (flags['no-auto-update']) process.env.BSCODE_NO_UPDATE_CHECK = '1';
  ensureHome();
  const here = () => resolve(typeof flags.cwd === 'string' ? flags.cwd : process.cwd());
  if (sub && UNSUPPORTED[sub]) die(`\`${sub}\` is not available on this backend: ${UNSUPPORTED[sub]}`);
  switch (sub) {
    case 'version': case 'v': if (flags.credits) { console.log(CREDITS_TEXT); return; } return cmdVersion(flags);
    // Hidden BS-only spellings, kept as aliases: `keys` = `login --status` / `login` / `logout`.
    case 'keys': return cmdKeys(rest, flags);
    case 'providers': case 'provider': return cmdProviders(rest, flags);
    case 'update': return cmdUpdate(flags);
    case 'config': return cmdConfig(rest, flags, here());
    case 'models': return cmdModels(flags);
    case 'doctor': return cmdDoctor(flags);
    case 'inspect': return cmdInspect(flags, applyFlags(effectiveConfig(here()), flags), here());
    case 'sessions': return cmdSessions(rest, flags, here());
    case 'export': return cmdExport(rest, flags, here());
    case 'usage': return cmdUsage(rest, flags, here());
    case 'du': case 'disk-usage': return cmdDu(flags);
    case 'mcp': return cmdMcp(rest, flags);
    case 'worktree': return cmdWorktree(rest, flags, here());
    case 'login': if (flags.status) return cmdKeys(['list'], flags); return cmdLogin(rest, flags, here(), readSecret, validateOpenRouterKey);
    case 'logout': return cmdLogout(rest, flags);
    case 'completions': return cmdCompletions(rest);
    case 'credits': case 'about': console.log(CREDITS_TEXT); return;
    case 'skills': {
      const cwd = here();
      const agents = !!flags['agents-skills'] || effectiveConfig().agentsSkills;
      for (const s of listSkills(cwd, agents)) console.log(`${s.name.padEnd(28)} ${s.source.padEnd(8)} ${s.description.slice(0, 100)}`);
      console.log(`\nfolders (first wins): ${skillRoots(cwd, agents).map((r) => r.path.replace(homedir(), '~')).join(' · ')}`);
      if (!agents) console.log(`shared ~/.agents/skills folders are off; opt in with --agents-skills, BS_AGENTS_SKILLS=1 or \`${COMMAND} config set agents_skills true\``);
      return;
    }
  }

  checkNode();
  syncProviders();
  // Catalogue refresh must not block the first frame or backend boot. The cache is used immediately.
  setTimeout(() => { void refreshOpenRouterModels(); }, 8000).unref?.();
  let cwd = here();
  if (!existsSync(cwd)) die(`no such directory ${cwd}`);
  let cfg = applyFlags(effectiveConfig(here()), flags);
  if (flags.print) {
    // An effort named on this command must be one the model lists; a saved default that does not fit is noticed at start and not sent.
    await ensureReasoningData(cfg);
    const asked = typeof flags['reasoning-effort'] === 'string' ? cfg.effort : '';
    if (asked) {
      const r = resolveLevel(reasoningFor(cfg.provider, cfg.model, cfg), asked);
      if ('error' in r) die(`reasoning effort ${asked} not available: ${cfg.model} ${r.error}`);
    }
  }
  const routeRisk = (cfg as { byoRouteRisk?: string }).byoRouteRisk;
  if (routeRisk && flags.print) die(`refusing to guess the provider: ${routeRisk}`);
  if (routeRisk) Object.defineProperty(cfg, 'projectWarnings', { value: [...projectWarningsOf(cfg), `${routeRisk} This session is using ${cfg.provider}.`], enumerable: false, configurable: true, writable: true });
  // Project warnings quote a repo's config file: control characters are dropped so a
  // hand-edited .bs/config.json cannot write escapes to the terminal.
  const safeWarn = (w: string) => w.replace(/[\x00-\x1f\x7f-\x9f]/g, '?');
  if (flags.print) for (const w of projectWarningsOf(cfg)) process.stderr.write(`\x1b[33m! ${safeWarn(w)}\x1b[0m\n`);
  const fmt = typeof flags['output-format'] === 'string' ? flags['output-format'] : 'plain';
  if (!['plain', 'text', 'json', 'streaming-json'].includes(fmt)) die(`--output-format ${fmt} is not available on this backend (plain | json | streaming-json; streaming-messages-json needs the reference message schema)`);
  const resumeId = resolveResume(flags, cwd);
  // The backend looks a saved session up under the folder it started in. Resuming from another folder would
  // open an empty chat, so a resume runs in the session's own folder.
  const startedIn = resumeId ? findSession(resumeId)?.cwd : undefined;
  if (startedIn && startedIn !== cwd && existsSync(startedIn)) {
    process.stderr.write(`resuming in ${startedIn.replace(homedir(), '~')}, where this session started\n`);
    cwd = startedIn;
    // The session resumes in its own folder; that folder's project settings come along.
    cfg = applyFlags(effectiveConfig(cwd), flags);
    if (flags.print) for (const w of projectWarningsOf(cfg)) process.stderr.write(`\x1b[33m! ${safeWarn(w)}\x1b[0m\n`);
  }
  if (flags.worktree !== undefined) {
    const wt = createWorktree(cwd, typeof flags.worktree === 'string' ? flags.worktree : undefined, typeof flags['worktree-ref'] === 'string' ? flags['worktree-ref'] : undefined);
    process.stderr.write(`worktree ${wt.name} at ${wt.path} (branch ${wt.branch})\n`);
    cwd = wt.path;
  }
  let promptArg = rest.join(' ').trim();
  if (typeof flags['prompt-file'] === 'string') {
    try { promptArg = [readFileSync(resolve(flags['prompt-file']), 'utf8').trim(), promptArg].filter(Boolean).join('\n\n'); } catch (e) { die(`cannot read --prompt-file: ${(e as Error).message}`); }
  }

  if (flags.print) {
    let text = promptArg || (await readStdin()).trim();
    const images: ImageAttachment[] = [];
    try {
      for (const p of imageArgs) images.push(loadImage(p, cwd));
      const refs = extractImageRefs(text, cwd);
      for (const p of refs.paths) images.push(loadImage(p, cwd));
      if (refs.paths.length) text = refs.text || 'Describe this image.';
    } catch (e) { die((e as Error).message); }
    if (!text && images.length) text = 'Describe this image.';
    if (!text) die('headless mode needs a prompt (argument, --prompt-file or stdin)');
    const saved = alwaysApproveSaved(cfg);
    if (saved) {
      process.stderr.write(`${COMMAND}: refusing to run: always-approve is saved in ${saved}, and a saved setting is not consent for an unattended, unsandboxed run.\n  Pass --yolo (or --always-approve) on this command to run it that way, or ${saved.startsWith('env ') ? `unset ${saved.slice(4)}` : `set another mode (\`${COMMAND} config set permission_mode ask\`)`}.\n`);
      process.exitCode = 2; return;
    }
    const aaf = alwaysApproveFlag(cfg);
    if (aaf) process.stderr.write(process.stderr.isTTY ? `\x1b[41;97;1m ${yoloBanner(aaf)} \x1b[0m\n` : `${yoloBanner(aaf)}\n`);
    await ensureOpenRouterKey(cfg);
    process.exitCode = await headless(cfg, cwd, text, images, resumeId, (fmt === 'text' ? 'plain' : fmt) as OutputFormat, !!flags['allow-declines']);
    return;
  }
  if (!process.stdin.isTTY || !process.stdout.isTTY) die('the TUI needs a terminal; use -p for headless runs');
  // The TUI shows its own one-step key screen when no OpenRouter key exists.
  const initialImages: ImageAttachment[] = [];
  try { for (const p of imageArgs) initialImages.push(loadImage(p, cwd)); } catch (e) { die((e as Error).message); }

  // A saved full-access choice is the mode they come back to. Headless still refuses it unless this command passes a flag.
  if (alwaysApproveSaved(cfg)) cfg.mode = 'always-approve';
  // The model stays unloaded until a prompt. The screen does not start the backend.
  // The screen libraries (React, ink, the TUI) load here, not before every command.
  const [{ default: React }, { render }, { App }, { enterScreen, FullscreenOutput, leaveScreen }] = await Promise.all([
    import('react'), import('ink'), import('./tui/App.js'), import('./tui/screen.js'),
  ]);
  // A terminal that reports no size (a pty nobody sized, e.g. `script` fed by a pipe) gets the inline renderer:
  // a fixed-height screen layout needs real rows and columns to place anything.
  const sized = (process.stdout.columns ?? 0) > 0 && (process.stdout.rows ?? 0) > 0;
  const alt = sized && !process.env.BS_NO_ALT_SCREEN && !flags['no-alt-screen'];
  // Fullscreen: alternate screen, hidden cursor, mouse wheel to the app (BS_NO_MOUSE=1 leaves the mouse to the
  // terminal, for native text selection), bracketed paste (B41). Ink paints through FullscreenOutput, which
  // places every row absolutely, so the terminal itself never scrolls. --no-alt-screen keeps the inline renderer.
  // r20: SGR mouse reporting (clicks and wheel) in the full-screen view; Shift+drag still selects text, /mouse toggles it.
  const mouse = alt && !process.env.BS_NO_MOUSE && !flags['no-mouse'];
  enterScreen({ alt, mouse, title: `${NAME} — ${cwd}` });
  // B44: every way out (quit, crash, SIGTERM, SIGINT, SIGHUP) restores the terminal; leaveScreen writes straight
  // to fd 1 once, ignoring a terminal that is gone.
  const restore = () => leaveScreen();
  leaveTerminal = restore;
  process.on('exit', restore);
  // A crash must land on the normal screen, where it stays readable, not on the alternate one that is thrown away.
  const onCrash = (err: unknown) => { restore(); process.stderr.write(`${COMMAND}: ${errorText(err)}\n${(err as Error)?.stack ?? ''}\n`); process.exit(1); };
  process.on('uncaughtException', onCrash);
  const out = alt ? new FullscreenOutput(process.stdout) : undefined;
  const app = render(React.createElement(App, { fullscreen: alt, cfg, cwd, initialPrompt: promptArg || undefined, initialImages, resume: resumeId, yoloFlag: alwaysApproveFlag(cfg), ascii: !!flags.ascii || !!process.env.BS_ASCII, noPlan: !!flags['no-plan'] || cfg.planMode === false, mouse }), { exitOnCtrlC: false, stdin: pasteStdin(process.stdin), ...(out ? { stdout: out as unknown as NodeJS.WriteStream } : {}) });
  let tuiSignal: NodeJS.Signals | undefined;
  const onTuiSignal = (sig: NodeJS.Signals) => {
    // B22: a closed terminal delivers SIGHUP more than once (the kernel to the foreground group, then the
    // shell to its jobs). Handle the first, ignore the rest (a one-shot listener let the second kill BS
    // before it dropped the empty session), and stop writing to a terminal that is gone.
    if (tuiSignal) return;
    tuiSignal = sig;
    if (sig === 'SIGHUP') {
      // B44: turn bracketed paste off while the terminal may still be open, then stop writing to it.
      restore();
      const mute = (() => true) as typeof process.stdout.write;
      process.stdout.write = mute; process.stderr.write = mute;
      process.stdout.on('error', () => undefined); process.stderr.on('error', () => undefined);
    }
    const q = (globalThis as any).__bsQuit as (() => void) | undefined;
    if (q) q(); else { restore(); process.exit(sig === 'SIGHUP' ? 129 : sig === 'SIGINT' ? 130 : 143); }
  };
  process.on('SIGTERM', onTuiSignal);
  process.on('SIGHUP', onTuiSignal);
  process.on('SIGINT', onTuiSignal);
  await app.waitUntilExit();
  process.removeListener('SIGTERM', onTuiSignal);
  process.removeListener('SIGHUP', onTuiSignal);
  process.removeListener('SIGINT', onTuiSignal);
  restore();
  process.removeListener('exit', restore);
  const info = (globalThis as any).__bsExitInfo as { sessionId?: string; resumed?: boolean } | undefined;
  if (info?.sessionId && !info.resumed && dropEmptySession(info.sessionId)) info.sessionId = undefined;
  if (info?.sessionId) process.stdout.write(`${NAME} session ${info.sessionId}\nresume: ${COMMAND} --resume ${info.sessionId}\n`);
  process.exit(tuiSignal ? (tuiSignal === 'SIGHUP' ? 129 : tuiSignal === 'SIGINT' ? 130 : 143) : 0);
}

main().catch((err) => { leaveTerminal(); process.stderr.write(`${COMMAND}: ${errorText(err)}\n`); process.exit(1); });
