/**
 * Module loader hook used by policy-hook. Rewrites, in memory only (files under node_modules stay as
 * shipped; install checks hash them):
 *  - sandbox-policy: the file-policy text the model sees says BS, not the harness name;
 *  - tool-subagent: each delegation tool's description gets BS's subagent note (the user's options
 *    and when to use each), and child options pass through BS (effort inheritance + a log line);
 *  - workflow-ptc: a workflow script cannot route a child to a model the user did not configure.
 * Every rewrite asserts that its anchor exists, so a harness update that moves the code fails loudly.
 */
type Next = (url: string, ctx: unknown) => Promise<{ format?: string; source?: string | ArrayBuffer | Uint8Array; shortCircuit?: boolean }>;

const POLICY = /\/@deepseek-ai\/dsh-sandbox-policy\/lib\/index\.js$/;
const SUBAGENT = /\/@deepseek-ai\/dsh-tool-subagent\/lib\/index\.js$/;
const WORKFLOW = /\/@deepseek-ai\/dsh-workflow-ptc\/lib\/index\.js$/;
const LLM = /\/@deepseek-ai\/dsh-llm\/lib\/index\.js$/;
const FS_LOCAL = /\/@deepseek-ai\/dsh-fs-local\/lib\/index\.js$/;
const TOOLS = /\/@deepseek-ai\/dsh-tools\/lib\/index\.js$/;

export function rebrandPolicyText(src: string): string {
  return src.replaceAll('Current DSH file policy', 'Current BS file policy').replaceAll('the DSH file sandbox', 'the BS file sandbox');
}

function swap(src: string, from: string, to: string, what: string): string {
  const i = src.indexOf(from);
  if (i < 0 || src.indexOf(from, i + 1) >= 0) throw new Error(`bs: harness ${what} changed; cannot apply the subagent setup (update BS)`);
  return src.slice(0, i) + to + src.slice(i + from.length);
}

// 0.2.2-rc.5: requestedAgentOptions() now takes (config, modelRequest, modelSelectionEnabled,
// modelSelectionPolicy, parentOptions). Wrap the resolved options with BS's override, keeping the
// call intact so the stock route preflight still sees the same value.
const SA_FROM = `const requestedChildAgentOptions = requestedAgentOptions(requiresRoutePreflight && providerRouteDefaults !== void 0 ? {
					...providerRouteDefaults,
					...config.agentOptions
				} : config.agentOptions, modelRequest, modelSelectionEnabled, modelSelectionPolicy, parentOptions);`;
const SA_TO = `const requestedChildAgentOptions = (globalThis.__bsChildOptions ?? ((_n, _p, o) => o))(toolName, parentOptions, requestedAgentOptions(requiresRoutePreflight && providerRouteDefaults !== void 0 ? {
					...providerRouteDefaults,
					...config.agentOptions
				} : config.agentOptions, modelRequest, modelSelectionEnabled, modelSelectionPolicy, parentOptions));`;
export function patchSubagentTool(src: string): string {
  let s = swap(src, 'description: wording.description + " This tool starts', 'description: wording.description + (globalThis.__bsSubagentNote?.(toolName) ?? "") + " This tool starts', 'subagent tool description');
  s = swap(s, SA_FROM, SA_TO, 'subagent child options');
  return s;
}

// 0.2.2-rc.5: the workflow child routing block kept its shape; only the surrounding code moved.
const WF_FROM = `\t\t\t...request.provider === void 0 && request.model === void 0 ? {} : { agentOptions: {
\t\t\t\t...request.provider === void 0 ? {} : { provider: request.provider },
\t\t\t\t...request.model === void 0 ? {} : { model: request.model }
\t\t\t} }`;
const WF_TO = `\t\t\t...(globalThis.__bsWorkflowChild ? globalThis.__bsWorkflowChild(request) : request.provider === void 0 && request.model === void 0 ? {} : { agentOptions: {
\t\t\t\t...request.provider === void 0 ? {} : { provider: request.provider },
\t\t\t\t...request.model === void 0 ? {} : { model: request.model }
\t\t\t} })`;
export function patchWorkflow(src: string): string {
  return swap(src.replace(/\r\n/g, '\n'), WF_FROM, WF_TO, 'workflow child routing');
}

const MAX_FROM = `const defaulted = config.maxTokens === void 0 && info.defaultMaxTokens !== void 0 ? {
				...config,
				maxTokens: info.defaultMaxTokens
			} : config;`;
const HOME_FROM = 'function localDisplayPath(cwd, path) {\n\tconst absoluteCwd';
const HOME_TO = 'function localDisplayPath(cwd, path) {\n\tpath = path.replace(/^~(?=\\/|$)/u, process.env.HOME || "~");\n\tconst absoluteCwd';
/** "~" and "~/…" are the home folder in read, write and edit paths: every file tool resolves its path through localDisplayPath. */
export function patchHomePaths(src: string): string {
  return swap(src.replace(/\r\n/g, '\n'), HOME_FROM, HOME_TO, 'home-folder paths');
}

const ALIAS_FROM = 'const validate = (args) => validateJsonSchemaValue(parameters, args, "");';
const ALIAS_TO = 'const validate = (args) => { if (args && typeof args === "object" && parameters?.properties?.file_path && args.file_path === undefined) { for (const k of ["path", "filepath", "file"]) { if (typeof args[k] === "string") { args.file_path = args[k]; delete args[k]; break; } } } return validateJsonSchemaValue(parameters, args, ""); };';
/**
 * The file tools (read, write, edit) take `path`, `filepath` and `file` for `file_path`: models often use them.
 * Every tool validates its arguments before it runs (and before its call is shown), so the alias is applied there.
 */
export function patchPathAliases(src: string): string {
  return swap(src.replace(/\r\n/g, '\n'), ALIAS_FROM, ALIAS_TO, 'file_path aliases');
}

/** Do not copy a model output cap onto the request. The provider rejects when its own limit is hit. */
export function patchNoOutputCap(src: string): string {
  return swap(src.replace(/\r\n/g, '\n'), MAX_FROM, 'const defaulted = config;', 'output cap');
}

type Loaded = { format?: string | null; source?: string | ArrayBuffer | Uint8Array | null; shortCircuit?: boolean };
function rewrite<R extends Loaded>(url: string, r: R): R {
  const which = POLICY.test(url) ? rebrandPolicyText : SUBAGENT.test(url) ? patchSubagentTool : WORKFLOW.test(url) ? patchWorkflow : LLM.test(url) ? patchNoOutputCap : FS_LOCAL.test(url) ? patchHomePaths : TOOLS.test(url) ? patchPathAliases : undefined;
  if (!which || r.source == null) return r;
  const text = typeof r.source === 'string' ? r.source : Buffer.from(r.source as Uint8Array).toString('utf8');
  return { ...r, source: which(text), shortCircuit: true };
}

/** Async hook for `module.register` (older Node): runs on the loader thread. */
export async function load(url: string, ctx: unknown, next: Next) {
  return rewrite(url, await next(url, ctx));
}

/**
 * Same rewrite as a synchronous in-thread hook for `module.registerHooks` (Node >= 22.15). The
 * async hook runs every one of the harness's module loads through a loader worker thread and
 * message port; this one costs a regex test per module.
 */
export function loadSync(url: string, ctx: unknown, next: (url: string, ctx?: unknown) => Loaded): Loaded {
  if (!POLICY.test(url) && !SUBAGENT.test(url) && !WORKFLOW.test(url) && !LLM.test(url) && !FS_LOCAL.test(url) && !TOOLS.test(url)) return next(url, ctx);
  return rewrite(url, next(url, ctx));
}
