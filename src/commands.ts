/**
 * Reference-CLI-style subcommands: sessions, export, usage, du, mcp, worktree, completions,
 * version, inspect, login/logout, config. The command surface table lives in COMMANDS.md.
 */
import { execFileSync, spawnSync } from 'node:child_process';
import { existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs';
import { homedir } from 'node:os';
import { basename, join, resolve } from 'node:path';
import { pathToFileURL } from 'node:url';
import { COMMAND, NAME, VERSION, PACKAGE_ROOT } from './brand.js';
import {
  DEFAULT_CONFIG, SETTINGS, applySetting, effectiveConfig, findEnvKeys, findSetting, loadConfig, maskKey, paths, resolveKey, saveConfig, saveKey,
  settingsView, settingValue, loadProjectConfig, projectConfigTarget, saveProjectConfig, projectWarningsOf, type BsConfig, type McpServerConfig, type ProjectConfig,
  subagentModelProblems,
} from './config.js';
import { fallbackChain, fallbackList, formatTarget, reasoningFor, ensureReasoningData, effortLine } from './models.js';
import { describeSpec, resolveLevel } from './reasoning.js';
import { subagentPlan, describePlan } from './subagents.js';
import { getMode, presetFor, isStrict, MODES, SANDBOX_PROFILES } from './modes.js';
import { listSkills } from './skills.js';
import { disabledPlugins, webStatus, webModelFor, webToolsWanted, bridgePluginPath, bridgeEnabled, acpMcpServers } from './harness.js';
import {
  deleteSession, diskUsage, exportJson, exportMarkdown, findSession, listSessions, renameSession, searchSessions, sessionUsage, writeExport,
  type SessionInfo,
} from './sessions.js';

export type Flags = Record<string, string | boolean | string[]>;
export function die(msg: string, code = 2): never { process.stderr.write(`${COMMAND}: ${msg}\n`); process.exit(code); }
const short = (p: string) => p.replace(homedir(), '~');
const str = (v: unknown): string | undefined => (typeof v === 'string' ? v : undefined);
const list = (v: unknown): string[] => (Array.isArray(v) ? v.map(String) : typeof v === 'string' ? [v] : []);
const ago = (t: number) => {
  const s = Math.max(0, Math.round((Date.now() - t) / 1000));
  return s < 60 ? `${s}s ago` : s < 3600 ? `${Math.round(s / 60)}m ago` : s < 86400 ? `${Math.round(s / 3600)}h ago` : `${Math.round(s / 86400)}d ago`;
};
const human = (b: number) => (b < 1024 ? `${b} B` : b < 1 << 20 ? `${(b / 1024).toFixed(1)} KB` : b < 1 << 30 ? `${(b / (1 << 20)).toFixed(1)} MB` : `${(b / (1 << 30)).toFixed(2)} GB`);

/** Reference-CLI commands that cannot work on this backend, with the reason (exit 2). */
export const UNSUPPORTED: Record<string, string> = {
  leader: 'the multi-client leader process is part of the reference backend; BS runs one harness per session',
  dashboard: 'the cross-session dashboard needs the reference leader; use `sessions list` / Ctrl+R',
  workspace: 'remote workspaces are a hosted service of the reference CLI',
  share: 'session sharing uploads to a hosted service; BS keeps sessions local (use `export`)',
  setup: 'the reference setup wizard signs in to a hosted account; BS needs only an OpenRouter key (`login`)',
  trace: 'trace upload goes to a hosted service; nothing leaves this computer',
  wrap: 'wrap runs the reference agent inside another terminal multiplexer protocol not offered by the harness',
  plugin: 'the reference plugin marketplace is not available; the harness plugins are fixed by BS',
  memory: 'the reference long-term memory service is not available on this backend',
  agent: 'the reference stdio/serve agent protocol is not offered; BS speaks ACP to the harness internally',
};

// ---------- version / inspect ----------
export function cmdVersion(f: Flags): void {
  if (f.json) { console.log(JSON.stringify({ name: NAME, command: COMMAND, version: VERSION, node: process.versions.node, platform: `${process.platform}-${process.arch}`, root: PACKAGE_ROOT }, null, 2)); return; }
  console.log(`${NAME} ${VERSION}`);
}

export async function bridgeModule(): Promise<any> {
  return import(pathToFileURL(bridgePluginPath()).href);
}

export async function cmdInspect(f: Flags, cfg: BsConfig, cwd: string): Promise<void> {
  await ensureReasoningData(cfg);
  const mode = getMode(cfg.mode);
  const preset = presetFor(mode, cfg.sandbox);
  const br = await bridgeModule();
  const hidden: string[] = br.hiddenPaths({ home: homedir(), bsHome: paths.home, cwd });
  const out = {
    version: VERSION,
    cwd,
    provider: cfg.provider,
    model: cfg.model,
    reasoning_effort: cfg.effort || 'default',
    reasoning: describeSpec(reasoningFor(cfg.provider, cfg.model, cfg)),
    reasoning_effort_sent: effortLine(cfg),
    permission_mode: mode.id,
    sandbox: { profile: cfg.sandbox || '(follows mode)', preset, strict: isStrict(cfg.sandbox), unsandboxed: preset === 'danger-full-access' },
    tool_network: preset === 'danger-full-access' ? 'unrestricted (always-approve is unsandboxed)' : isStrict(cfg.sandbox) ? 'blocked (strict)' : cfg.toolNetwork ? 'allowed (tool_network)' : 'blocked; one command at a time on approval',
    hidden_paths: hidden.map(short),
    permissions: cfg.permissions,
    rules: cfg.rules || '',
    web_search: webToolsWanted(cfg),
    web_tools: webStatus(cfg, resolveKey('openrouter', cfg).source !== 'none'),
    web_model: webModelFor(cfg),
    mcp_servers: acpMcpServers(cfg).map((s: any) => ({ name: s.name, type: 'url' in s ? 'http' : 'stdio' })),
    skills: listSkills(cwd, cfg.agentsSkills).map((s) => `${s.name} (${s.source})`),
    harness_plugins_disabled: disabledPlugins(cfg),
    bridge: bridgeEnabled(),
    env_keys_not_used: findEnvKeys(cfg, cwd).map((h) => `${h.name} in ${short(h.file)}`),
  };
  if (f.json) { console.log(JSON.stringify(out, null, 2)); return; }
  for (const [k, v] of Object.entries(out)) console.log(`${k.padEnd(26)} ${typeof v === 'string' || typeof v === 'boolean' ? v : JSON.stringify(v)}`);
}

// ---------- config ----------
export async function cmdConfig(rest: string[], f: Flags, cwd = process.cwd()): Promise<void> {
  const [sub = 'show', key, ...val] = rest;
  const project = !!f.project;
  if (sub === 'path') { console.log(project ? projectConfigTarget(cwd) : paths.config); return; }
  const cfg = loadConfig();
  const proj = loadProjectConfig(cwd);
  if (sub === 'show' || sub === 'list') {
    const eff = effectiveConfig(cwd);
    if (f.json) { console.log(JSON.stringify({ ...settingsView(eff), ...(proj.file ? { project_file: proj.file, project_keys: Object.keys(proj.values) } : {}) }, null, 2)); return; }
    for (const s of SETTINGS) {
      const fromProject = proj.file && (proj.values as Record<string, unknown>)[s.field] !== undefined;
      console.log(`${s.key.padEnd(28)} ${JSON.stringify(settingValue(eff, s)) ?? '(unset)'}${fromProject ? ' [project]' : ''}`.padEnd(68) + `  ${s.help}`);
    }
    console.log(`${'permissions'.padEnd(28)} ${JSON.stringify(cfg.permissions)}`);
    console.log(`${'mcp_servers'.padEnd(28)} ${Object.keys(cfg.mcpServers).join(', ') || '(none)'}  (\`${COMMAND} mcp list\`)`);
    console.log(`\nfallback in force: ${describeFallback(eff)}`);
    console.log(`subagents:\n${describePlanSafe(eff).map((l) => `  ${l}`).join('\n')}`);
    console.log(`\nfile: ${short(paths.config)} · set with \`${COMMAND} config set <key> <value>\``);
    for (const w of projectWarningsOf(eff)) console.log(`! ${w}`);
    if (proj.file) console.log(`project file: ${short(proj.file)} (overrides ${Object.keys(proj.values).join(', ') || 'nothing'}; it can change which models get your prompts and what they cost) · \`${COMMAND} config set --project <key> <value>\``);
    return;
  }
  if (sub === 'get') {
    if (!key) die(`usage: ${COMMAND} config get <key>`);
    const def = findSetting(key);
    if (!def) die(`unknown setting ${key}; known: ${SETTINGS.map((s) => s.key).join(', ')}`);
    const v = settingValue(project ? proj.values as Partial<BsConfig> : effectiveConfig(cwd), def);
    console.log(v === undefined ? '(unset)' : typeof v === 'string' ? v : JSON.stringify(v));
    return;
  }
  if (sub === 'set' || sub === 'unset') {
    if (!key) die(`usage: ${COMMAND} config ${sub} [--project] <key>${sub === 'set' ? ' <value>' : ''}`);
    try {
      const def0 = findSetting(key);
      if (!def0) throw new Error(`unknown setting ${key}`);
      if (project) {
        if (!def0.project) throw new Error(`${def0.key} is a user setting; per project: ${SETTINGS.filter((s) => s.project).map((s) => s.key).join(', ')}`);
        const file = proj.file ?? projectConfigTarget(cwd);
        const values = { ...proj.values } as Record<string, unknown>;
        if (sub === 'unset') {
          if (def0.kind === 'submodelopts' || def0.kind === 'subeffortopts') { const prev = values[def0.field] as { mode: string; options?: unknown[] } | undefined; if (prev) { delete prev.options; if (prev.mode === 'options') prev.mode = 'inherit'; } }
          else delete values[def0.field];
        } else {
          // Options/mode edits start from what the project has, else from the user's value.
          const base = { ...cfg, ...values } as BsConfig;
          applySetting(base, key, val.join(' '));
          if ((base as any)[def0.field] === undefined) delete values[def0.field]; else values[def0.field] = (base as any)[def0.field];
        }
        const note = saveProjectConfig(file, values as ProjectConfig);
        console.log(`${def0.key} = ${JSON.stringify(settingValue(values as Partial<BsConfig>, def0)) ?? '(unset)'} [project ${short(file)}]`);
        if (note) console.log(`note: ${note.replace(file, short(file))}`);
        return;
      }
      const def = sub === 'unset' ? def0 : applySetting(cfg, key, val.join(' '));
      if (sub === 'set' && def.kind === 'effort' && cfg.effort) {
        // Only levels the selected model lists (OpenRouter's metadata, or what you declared for your provider).
        await ensureReasoningData(cfg);
        const r = resolveLevel(reasoningFor(cfg.provider, cfg.model, cfg), cfg.effort);
        if ('error' in r) throw new Error(`reasoning effort ${cfg.effort} not available: ${cfg.model} ${r.error}`);
      }
      if (sub === 'unset') {
        if (def.kind === 'submodelopts' || def.kind === 'subeffortopts') { const prev = (cfg as any)[def.field]; delete prev.options; if (prev.mode === 'options') prev.mode = 'inherit'; }
        else { const d = (DEFAULT_CONFIG as any)[def.field]; if (d === undefined) delete (cfg as any)[def.field]; else (cfg as any)[def.field] = JSON.parse(JSON.stringify(d)); }
      }
      // B43: unset removes the key from the file (the default applies again); set writes only this key on top of the file.
      const simpleUnset = sub === 'unset' && def.kind !== 'submodelopts' && def.kind !== 'subeffortopts';
      saveConfig(cfg, simpleUnset ? { unset: [def.field] } : { set: [def.field] });
      console.log(`${def.key} = ${JSON.stringify(settingValue(cfg, def)) ?? '(unset)'}`);
      if (def.kind === 'submodel' || def.kind === 'submodelopts') for (const w of subagentModelProblems(cfg.subagentModel, cfg).warnings) process.stderr.write(`warning: subagent model ${w}\n`);
      if (proj.file && def.project && (proj.values as Record<string, unknown>)[def.field] !== undefined) console.log(`note: ${short(proj.file)} sets ${def.key} for this project and wins here`);
    } catch (e) { die((e as Error).message); }
    return;
  }
  die(`unknown config subcommand ${sub} (show | get | set | unset | path; --project for this project's .bs/config.json)`);
}
function describePlanSafe(cfg: BsConfig): string[] {
  try { return describePlan(subagentPlan(cfg)); } catch (e) { return [`(invalid: ${(e as Error).message})`]; }
}
/** "a → b" with where the list comes from. */
export function describeFallback(cfg: BsConfig): string {
  const { source } = fallbackList(cfg);
  const chain = fallbackChain(cfg).map((t) => formatTarget(t, cfg.provider)).join(' → ');
  const why = source === 'config' ? (chain ? 'your list' : 'off (empty list)') : source === 'provider' ? `${cfg.provider} provider list` : source === 'default-free' ? 'default for :free models' : 'none (not a :free model; set fallback_models to add one)';
  return chain ? `${chain} (${why})` : why;
}

// ---------- sessions / export / usage / du ----------
function pickSession(ref: string | undefined, cwd: string): SessionInfo {
  if (!ref) die('session id required (see `' + COMMAND + ' sessions list`)');
  const s = ref === 'last' || ref === 'latest' ? listSessions({ cwd })[0] ?? listSessions()[0] : findSession(ref);
  if (!s) die(`no session ${ref}`);
  return s;
}
function sessionLine(s: SessionInfo): string {
  return `${s.id.slice(0, 8)}  ${ago(s.updatedAt).padEnd(8)} ${String(s.turns).padStart(3)} ${s.turns === 1 ? 'turn ' : 'turns'}  ${short(s.cwd).padEnd(28).slice(0, 28)}  ${s.title.slice(0, 60)}`;
}
export function cmdSessions(rest: string[], f: Flags, cwd: string): void {
  const [sub = 'list', ...args] = rest;
  const n = Number(str(f.limit) ?? 20) || 20;
  if (sub === 'list' || sub === 'ls') {
    const all = f.all ? listSessions() : listSessions({ cwd });
    if (f.json) { console.log(JSON.stringify(all.slice(0, n), null, 2)); return; }
    if (!all.length) { console.log(f.all ? 'no sessions yet' : `no sessions for ${short(cwd)} (use --all for every folder)`); return; }
    for (const s of all.slice(0, n)) console.log(sessionLine(s));
    if (all.length > n) console.log(`… ${all.length - n} more (-n ${all.length})`);
    console.log(`\nresume: ${COMMAND} --resume <id|title>   continue the latest: ${COMMAND} --continue`);
    return;
  }
  if (sub === 'search') {
    const q = args.join(' ').trim();
    if (!q) die(`usage: ${COMMAND} sessions search <query>`);
    const hits = searchSessions(q).slice(0, n);
    if (f.json) { console.log(JSON.stringify(hits.map((h) => ({ ...h.s, hit: h.hit })), null, 2)); return; }
    if (!hits.length) { console.log(`no session mentions "${q}"`); return; }
    for (const h of hits) console.log(`${sessionLine(h.s)}\n          … ${h.hit}`);
    return;
  }
  if (sub === 'delete' || sub === 'rm') {
    if (!args.length) die(`usage: ${COMMAND} sessions delete <id>…`);
    for (const ref of args) { const s = pickSession(ref, cwd); deleteSession(s); console.log(`deleted ${s.id} (${s.title})`); }
    return;
  }
  if (sub === 'rename') {
    const [ref, ...t] = args;
    const s = pickSession(ref, cwd);
    renameSession(s.id, t.join(' '));
    console.log(`${s.id}: ${t.join(' ') || '(title cleared)'}`);
    return;
  }
  if (sub === 'show' || sub === 'info') {
    const s = pickSession(args[0], cwd);
    const u = sessionUsage(s);
    console.log(JSON.stringify({ ...s, usage: { input: u.input, output: u.output, total: u.total } }, null, 2));
    return;
  }
  die(`unknown sessions subcommand ${sub} (list | search | delete | rename | show)`);
}

function copyToClipboard(text: string): string {
  const tries: [string, string[]][] = process.platform === 'darwin' ? [['pbcopy', []]]
    : [['wl-copy', []], ['xclip', ['-selection', 'clipboard']], ['xsel', ['--clipboard', '--input']]];
  for (const [cmd, a] of tries) {
    const r = spawnSync(cmd, a, { input: text, timeout: 5000, stdio: ['pipe', 'ignore', 'ignore'] });
    if (r.status === 0) return cmd;
  }
  // OSC 52: the terminal copies it.
  if (process.stdout.isTTY) { process.stdout.write(`\x1b]52;c;${Buffer.from(text).toString('base64')}\x07`); return 'terminal (OSC 52)'; }
  throw new Error('no clipboard tool (pbcopy, wl-copy, xclip, xsel) and stdout is not a terminal');
}
export { copyToClipboard };

export function cmdExport(rest: string[], f: Flags, cwd: string): void {
  const [ref, out] = rest;
  const s = pickSession(ref, cwd);
  const json = !!f.json || (out ?? '').endsWith('.json');
  const text = json ? exportJson(s) : exportMarkdown(s);
  if (f.clipboard) { console.log(`copied ${s.id} transcript to the clipboard via ${copyToClipboard(text)}`); return; }
  if (!out) { process.stdout.write(text + '\n'); return; }
  writeExport(text, resolve(out));
  console.log(`exported ${s.id} to ${resolve(out)} (${json ? 'json' : 'markdown'}, mode 0600)`);
}

export function cmdUsage(rest: string[], f: Flags, cwd: string): void {
  const [ref, turnArg] = rest;
  const s = pickSession(ref ?? 'last', cwd);
  const u = sessionUsage(s);
  const turns = turnArg !== undefined ? u.turns.filter((t) => t.turn === Number(turnArg)) : u.turns;
  if (turnArg !== undefined && !turns.length) die(`session ${s.id} has no turn ${turnArg}`);
  if (f.json) { console.log(JSON.stringify({ session_id: s.id, ...(turnArg !== undefined ? { turns } : u) }, null, 2)); return; }
  console.log(`session ${s.id} · ${s.title}`);
  console.log(`${'turn'.padStart(4)} ${'input'.padStart(10)} ${'output'.padStart(9)} ${'total'.padStart(10)}  models`);
  for (const t of turns) console.log(`${String(t.turn).padStart(4)} ${String(t.input).padStart(10)} ${String(t.output).padStart(9)} ${String(t.total).padStart(10)}  ${t.models.join(', ')}`);
  if (turnArg === undefined) console.log(`${'all'.padStart(4)} ${String(u.input).padStart(10)} ${String(u.output).padStart(9)} ${String(u.total).padStart(10)}`);
  console.log('cost: OpenRouter bills by token; see https://openrouter.ai/activity (free models cost nothing)');
}

export function cmdDu(f: Flags): void {
  const rows = diskUsage();
  if (f.json) { console.log(JSON.stringify(rows, null, 2)); return; }
  for (const r of rows) console.log(`${r.area.padEnd(14)} ${human(r.bytes).padStart(10)}  ${short(r.path)}`);
}

// ---------- mcp ----------
function parseKv(items: string[], sep: '=' | ':'): Record<string, string> {
  const o: Record<string, string> = {};
  for (const it of items) {
    const i = it.indexOf(sep);
    if (i <= 0) die(`bad ${sep === '=' ? 'env KEY=value' : 'header "Name: value"'}: ${it}`);
    o[it.slice(0, i).trim()] = it.slice(i + 1).trim();
  }
  return o;
}
function mcpLine(name: string, m: McpServerConfig): string {
  const what = m.url ? m.url : [m.command, ...(m.args ?? [])].join(' ');
  return `${name.padEnd(18)} ${(m.url ? 'http' : 'stdio').padEnd(6)} ${m.enabled === false ? 'disabled' : 'enabled '}  ${what}${m.env ? `  env: ${Object.keys(m.env).join(',')}` : ''}${m.headers ? `  headers: ${Object.keys(m.headers).join(',')}` : ''}`;
}
export async function cmdMcp(rest: string[], f: Flags): Promise<void> {
  const [sub = 'list', name, target, ...args] = rest;
  const cfg = loadConfig();
  if (sub === 'list' || sub === 'ls') {
    if (f.json) { console.log(JSON.stringify(settingsView(cfg).mcp_servers, null, 2)); return; }
    const all = Object.entries(cfg.mcpServers);
    if (!all.length) { console.log(`no MCP servers · add one: ${COMMAND} mcp add <name> <command|url> [args…]`); return; }
    for (const [n, m] of all) console.log(mcpLine(n, m));
    return;
  }
  if (sub === 'add') {
    if (!name || !target) die(`usage: ${COMMAND} mcp add <name> <command|url> [args…] [-t stdio|http] [-e KEY=value]… [-H "Name: value"]…`);
    if (!/^[\w.-]+$/.test(name)) die(`bad server name ${name}`);
    const type = str(f.transport) ?? (/^https?:\/\//.test(target) ? 'http' : 'stdio');
    if (type === 'sse') die('sse transport is not supported by the harness over ACP; use http (streamable HTTP)');
    if (type !== 'stdio' && type !== 'http') die('transport must be stdio or http');
    if (str(f.scope) && str(f.scope) !== 'user') die('only user scope is supported (servers live in the BS settings file)');
    const m: McpServerConfig = type === 'http'
      ? { type: 'http', url: target, ...(list(f.header).length ? { headers: parseKv(list(f.header), ':') } : {}) }
      : { type: 'stdio', command: target, args, ...(list(f.env).length ? { env: parseKv(list(f.env), '=') } : {}) };
    if (type === 'http') { try { const u = new URL(target); if (u.protocol === 'http:' && !/^(localhost|127\.|\[::1\])/.test(u.host)) process.stderr.write('warning: plain http to a remote host\n'); } catch { die(`bad URL ${target}`); } }
    cfg.mcpServers = { ...cfg.mcpServers, [name]: m };
    saveConfig(cfg);
    console.log(`added MCP server ${mcpLine(name, m)}\n(available in new sessions; MCP tools run outside the shell sandbox, approve them like any tool)`);
    return;
  }
  if (sub === 'remove' || sub === 'rm') {
    if (!name || !cfg.mcpServers[name]) die(`no MCP server ${name ?? ''}`);
    delete cfg.mcpServers[name];
    saveConfig(cfg);
    console.log(`removed MCP server ${name}`);
    return;
  }
  if (sub === 'enable' || sub === 'disable') {
    if (!name || !cfg.mcpServers[name]) die(`no MCP server ${name ?? ''}`);
    cfg.mcpServers[name] = { ...cfg.mcpServers[name], enabled: sub === 'enable' };
    saveConfig(cfg);
    console.log(`${sub}d MCP server ${name}`);
    return;
  }
  if (sub === 'doctor') {
    const which = name ? { [name]: cfg.mcpServers[name] } : cfg.mcpServers;
    if (name && !cfg.mcpServers[name]) die(`no MCP server ${name}`);
    const results: { name: string; ok: boolean; detail: string }[] = [];
    for (const [n, m] of Object.entries(which)) results.push({ name: n, ...(await probeMcp(m)) });
    if (f.json) { console.log(JSON.stringify(results, null, 2)); return; }
    if (!results.length) console.log('no MCP servers configured');
    for (const r of results) console.log(`${r.ok ? 'ok  ' : 'NO  '} ${r.name.padEnd(18)} ${r.detail}`);
    if (results.some((r) => !r.ok)) process.exitCode = 1;
    return;
  }
  die(`unknown mcp subcommand ${sub} (list | add | remove | enable | disable | doctor)`);
}

/** MCP initialize handshake: stdio (spawn, one JSON-RPC line) or http (POST). */
async function probeMcp(m: McpServerConfig): Promise<{ ok: boolean; detail: string }> {
  if (m.enabled === false) return { ok: true, detail: 'disabled' };
  const init = { jsonrpc: '2.0', id: 1, method: 'initialize', params: { protocolVersion: '2025-06-18', capabilities: {}, clientInfo: { name: COMMAND, version: VERSION } } };
  if (m.url) {
    try {
      const res = await fetch(m.url, { method: 'POST', headers: { 'content-type': 'application/json', accept: 'application/json, text/event-stream', ...(m.headers ?? {}) }, body: JSON.stringify(init), signal: AbortSignal.timeout(8000) });
      const body = await res.text();
      const name = /"serverInfo"\s*:\s*\{[^}]*"name"\s*:\s*"([^"]+)"/.exec(body)?.[1];
      return res.ok ? { ok: true, detail: `http ${res.status}${name ? ` · server ${name}` : ''}` } : { ok: false, detail: `http ${res.status}` };
    } catch (e) { return { ok: false, detail: (e as Error).message }; }
  }
  const r = spawnSync(m.command!, m.args ?? [], { input: JSON.stringify(init) + '\n', timeout: 8000, env: { ...process.env, ...(m.env ?? {}) }, encoding: 'utf8', killSignal: 'SIGKILL' });
  if (r.error && (r.error as any).code === 'ENOENT') return { ok: false, detail: `command not found: ${m.command}` };
  const name = /"serverInfo"\s*:\s*\{[^}]*"name"\s*:\s*"([^"]+)"/.exec(r.stdout ?? '')?.[1];
  if (/"result"/.test(r.stdout ?? '')) return { ok: true, detail: `stdio initialize ok${name ? ` · server ${name}` : ''}` };
  return { ok: false, detail: `no initialize response (${(r.stderr || r.stdout || String(r.error ?? 'exit ' + r.status)).trim().split('\n')[0].slice(0, 120)})` };
}

// ---------- worktree ----------
interface WtEntry { id: string; name: string; path: string; branch: string; repo: string; ref: string; created: number }
const wtIndex = () => join(paths.home, 'worktrees', 'index.json');
function readWt(): WtEntry[] { try { return JSON.parse(readFileSync(wtIndex(), 'utf8')); } catch { return []; } }
function writeWt(l: WtEntry[]): void { mkdirSync(join(paths.home, 'worktrees'), { recursive: true, mode: 0o700 }); writeFileSync(wtIndex(), JSON.stringify(l, null, 2), { mode: 0o600 }); }
function gitRoot(cwd: string): string {
  try { return execFileSync('git', ['-C', cwd, 'rev-parse', '--show-toplevel'], { encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim(); }
  catch { return die(`${short(cwd)} is not inside a git repository`); }
}
export function createWorktree(cwd: string, name?: string, ref?: string): WtEntry {
  const repo = gitRoot(cwd);
  const id = Math.random().toString(36).slice(2, 8);
  const nm = (name || `bs-${id}`).replace(/[^\w.-]/g, '-');
  const path = join(paths.home, 'worktrees', basename(repo), nm);
  if (existsSync(path)) die(`worktree ${short(path)} already exists`);
  const branch = `bs/${nm}`;
  mkdirSync(join(paths.home, 'worktrees', basename(repo)), { recursive: true, mode: 0o700 });
  const r = spawnSync('git', ['-C', repo, 'worktree', 'add', '-b', branch, path, ref || 'HEAD'], { encoding: 'utf8' });
  if (r.status !== 0) die(`git worktree add failed: ${(r.stderr || r.stdout).trim()}`);
  const e: WtEntry = { id, name: nm, path, branch, repo, ref: ref || 'HEAD', created: Date.now() };
  writeWt([...readWt(), e]);
  return e;
}
function findWt(ref: string): WtEntry | undefined {
  const abs = resolve(ref);
  return readWt().find((w) => w.id === ref || w.name === ref || w.path === abs);
}
export function cmdWorktree(rest: string[], f: Flags, cwd: string): void {
  const [sub = 'list', ...args] = rest;
  if (sub === 'create' || sub === 'new') {
    const e = createWorktree(cwd, args[0], str(f['worktree-ref']) ?? str(f.ref));
    console.log(`created worktree ${e.name} (${e.id}) at ${short(e.path)} on branch ${e.branch} from ${e.ref}\nstart there: ${COMMAND} --cwd ${short(e.path)}`);
    return;
  }
  if (sub === 'list' || sub === 'ls') {
    const l = readWt().filter((w) => existsSync(w.path));
    if (f.json) { console.log(JSON.stringify(l, null, 2)); return; }
    if (!l.length) { console.log(`no BS worktrees · create one: ${COMMAND} worktree create [name] or ${COMMAND} -w`); return; }
    for (const w of l) console.log(`${w.id}  ${w.name.padEnd(20)} ${w.branch.padEnd(24)} ${short(w.path)}  (${basename(w.repo)}, ${ago(w.created)})`);
    return;
  }
  if (sub === 'show') {
    const w = findWt(args[0] ?? '');
    if (!w) die(`no worktree ${args[0] ?? ''}`);
    const st = spawnSync('git', ['-C', w.path, 'status', '--short', '--branch'], { encoding: 'utf8' }).stdout;
    const sess = listSessions({ cwd: w.path });
    console.log(JSON.stringify({ ...w, status: st.trim().split('\n'), sessions: sess.map((s) => s.id) }, null, 2));
    return;
  }
  if (sub === 'rm' || sub === 'remove') {
    if (!args.length) die(`usage: ${COMMAND} worktree rm <id|name|path>… [-f]`);
    const l = readWt();
    for (const ref of args) {
      const w = findWt(ref);
      if (!w) die(`no worktree ${ref}`);
      const r = spawnSync('git', ['-C', w.repo, 'worktree', 'remove', ...(f.force ? ['--force'] : []), w.path], { encoding: 'utf8' });
      if (r.status !== 0) die(`git worktree remove failed: ${(r.stderr || '').trim()} (use -f to discard changes)`);
      if (f.force || !f['keep-branch']) spawnSync('git', ['-C', w.repo, 'branch', f.force ? '-D' : '-d', w.branch], { encoding: 'utf8' });
      l.splice(l.findIndex((x) => x.id === w.id), 1);
      console.log(`removed worktree ${w.name} (${short(w.path)})`);
    }
    writeWt(l);
    return;
  }
  if (sub === 'gc' || sub === 'prune') {
    const age = str(f['max-age']);
    let maxMs = Infinity;
    if (age !== undefined) {
      const m = /^(\d+)\s*(m|h|d|w)?$/i.exec(age);
      if (!m) die('--max-age takes a duration like 30m, 12h, 7d or 2w');
      maxMs = Number(m[1]) * ({ m: 60e3, h: 3600e3, d: 86400e3, w: 604800e3 } as Record<string, number>)[(m[2] ?? 'd').toLowerCase()];
    }
    const dry = !!f['dry-run'];
    const keep: WtEntry[] = [];
    const repos = new Set<string>();
    let n = 0;
    for (const w of readWt()) {
      if (!existsSync(w.path)) { console.log(`${dry ? 'would drop' : 'dropped'} missing ${w.name} (${short(w.path)})`); repos.add(w.repo); n++; continue; }
      if (Date.now() - w.created > maxMs) {
        const dirty = spawnSync('git', ['-C', w.path, 'status', '--porcelain'], { encoding: 'utf8' }).stdout.trim() !== '';
        if (dirty && !f.force) { console.log(`kept ${w.name}: uncommitted changes (use -f)`); keep.push(w); continue; }
        if (!dry) {
          const r = spawnSync('git', ['-C', w.repo, 'worktree', 'remove', ...(f.force ? ['--force'] : []), w.path], { encoding: 'utf8' });
          if (r.status !== 0) { console.log(`kept ${w.name}: ${(r.stderr || '').trim()}`); keep.push(w); continue; }
        }
        console.log(`${dry ? 'would remove' : 'removed'} stale ${w.name} (${ago(w.created)})`); n++; continue;
      }
      keep.push(w);
    }
    if (!dry) { for (const r of repos) if (existsSync(r)) spawnSync('git', ['-C', r, 'worktree', 'prune'], { encoding: 'utf8' }); writeWt(keep); }
    console.log(n ? `${dry ? 'would clean' : 'cleaned'} ${n} worktree${n === 1 ? '' : 's'}` : 'nothing to clean');
    return;
  }
  die(`unknown worktree subcommand ${sub} (create | list | show | rm | gc)`);
}

// ---------- login / logout (bring your own key) ----------
export async function cmdLogin(rest: string[], f: Flags, cwd: string, readSecret: (p: string) => Promise<string>, validate: (k: string) => Promise<{ ok: boolean; status?: number; error?: string; freeTier?: boolean }>): Promise<void> {
  const cfg = effectiveConfig();
  if (f.oauth || f['device-auth']) die('there is no account sign-in: BS uses your own API key (OpenRouter by default). Run `' + COMMAND + ' login` and paste the key.');
  if (f['import-env']) {
    const hits = findEnvKeys(cfg, cwd);
    if (!hits.length) { console.log('no provider keys found in .env files (checked ./.env, ./.env.local, ~/.env)'); return; }
    for (const h of hits) {
      let yes = !!f.yes;
      if (!yes && process.stdin.isTTY) {
        const a = await readLine(`import ${h.name} (${maskKey(h.value)}) from ${short(h.file)} as the ${h.provider} key? [y/N] `);
        yes = /^y(es)?$/i.test(a.trim());
      }
      if (!yes) { console.log(`skipped ${h.name} from ${short(h.file)}${process.stdin.isTTY ? '' : ' (pass --yes to import without a prompt)'}`); continue; }
      saveKey(h.provider, h.value);
      console.log(`imported ${h.provider} key from ${short(h.file)} into ${short(paths.keys)} (0600)`);
    }
    return;
  }
  const prov = rest[0] ?? 'openrouter';
  if (prov !== 'openrouter' && !cfg.providers[prov]) die(`unknown provider ${prov}; add it with \`${COMMAND} providers add ${prov}\``);
  const key = await readSecret(`${prov} API key (input hidden): `);
  if (!key) die('no key entered');
  if (prov === 'openrouter' && !f['no-validate']) {
    const chk = await validate(key);
    if (!chk.ok && chk.status !== undefined) die(`${chk.error}; not saved (use --no-validate to save anyway)`);
    if (!chk.ok) process.stderr.write(`warning: ${chk.error}; saving without checking\n`);
  }
  saveKey(prov, key);
  console.log(`logged in: ${prov} key saved to ${short(paths.keys)} (mode 0600)`);
}
export function cmdLogout(rest: string[], f: Flags): void {
  const cfg = loadConfig();
  const provs = f.all || !rest.length ? ['openrouter', ...Object.keys(cfg.providers)] : rest;
  for (const p of provs) {
    const before = resolveKey(p, cfg);
    saveKey(p, undefined);
    console.log(`${p}: ${before.source === 'file' ? 'stored key removed' : before.source === 'env' ? `no stored key (env ${before.envName} still set; unset it yourself)` : 'no stored key'}`);
  }
}
function readLine(q: string): Promise<string> {
  return new Promise((res) => {
    process.stderr.write(q);
    let buf = '';
    const on = (d: Buffer) => { buf += d.toString('utf8'); if (buf.includes('\n')) { process.stdin.off('data', on); process.stdin.pause(); res(buf.split('\n')[0]); } };
    process.stdin.resume(); process.stdin.on('data', on);
  });
}

// ---------- completions ----------
export const SUBCOMMANDS = ['config', 'completions', 'doctor', 'du', 'export', 'inspect', 'login', 'logout', 'mcp', 'models', 'providers', 'sessions', 'update', 'usage', 'version', 'worktree'];
/** BS-only spellings with no reference counterpart: accepted, hidden from help and completions. */
export const HIDDEN_SUBCOMMANDS = ['keys', 'credits', 'about', 'skills'];
export const TOP_FLAGS = ['--always-approve', '--yolo', '--dangerously-skip-permissions', '--permission-mode', '--sandbox', '--tool-network', '--allow-declines', '--allow', '--deny', '--allowedTools', '--disallowedTools', '--tools', '--disallowed-tools',
  '--model', '-m', '--variant', '--reasoning-effort', '--effort', '--rules', '--append-system-prompt', '--print', '-p', '--single', '--prompt-file', '--output-format', '--resume', '-r', '--continue', '-c', '--worktree', '-w', '--worktree-ref',
  '--no-plan', '--disable-web-search', '--no-alt-screen', '--no-auto-update', '--cwd', '--provider', '--image', '-i', '--version', '-v', '--help', '-h',
  '--harness-mode', '--team'];
export function cmdCompletions(rest: string[]): void {
  const sh = rest[0] ?? '';
  const subs = SUBCOMMANDS.join(' '), flags = TOP_FLAGS.join(' ');
  if (sh === 'bash') {
    console.log(`_${COMMAND}() { local cur="\${COMP_WORDS[COMP_CWORD]}"; if [ "$COMP_CWORD" -eq 1 ] && [[ "$cur" != -* ]]; then COMPREPLY=( $(compgen -W "${subs}" -- "$cur") ); else COMPREPLY=( $(compgen -W "${flags}" -- "$cur") ); fi; }\ncomplete -o default -F _${COMMAND} ${COMMAND}`);
  } else if (sh === 'zsh') {
    console.log(`#compdef ${COMMAND}\n_${COMMAND}() { if (( CURRENT == 2 )); then compadd -- ${subs} ${flags}; else compadd -- ${flags}; fi; }\ncompdef _${COMMAND} ${COMMAND}`);
  } else if (sh === 'fish') {
    console.log(SUBCOMMANDS.map((s) => `complete -c ${COMMAND} -n __fish_use_subcommand -a ${s}`).join('\n') + '\n' + TOP_FLAGS.filter((x) => x.startsWith('--')).map((x) => `complete -c ${COMMAND} -l ${x.slice(2)}`).join('\n'));
  } else die(`usage: ${COMMAND} completions <bash|zsh|fish>`);
}

export { MODES, SANDBOX_PROFILES };
