import React, { useCallback, useEffect, useMemo, useRef, useState } from 'react';
import { EditTracker } from '../diff.js';
import { Box, Text, useApp, useInput, useStdin, useStdout } from 'ink';
import { ChatViewport, pinnedPrompt, transcriptRows, type Pin } from './ChatViewport.js';
import { normalizeSel, selectedText, type Pt } from './select.js';
import { SCROLL_START, WHEEL_ROWS, pageRows, scrollBy, syncTotal, toBottom, toTop, windowOf, type ScrollState } from './viewport.js';
import { execFile, execSync } from 'node:child_process';
import { homedir } from 'node:os';
import type * as acp from '@agentclientprotocol/sdk';
import { C, R, MODE_COLOR } from './theme.js';
import { DashboardScreen, dashHit, dashWindow, type DashSession } from './dashboard.js';
import { MenuSlot, commandMatches, modelSearchQuery } from './menu.js';
import { editQueue, enterQueue, injectTarget, moveQueue, queueAction, removeQueue, sendNow } from './queue.js';
import { createTranscriptRenderer, promptBox, statusSegs, dropLogEchoes, applyToolCall, settleRunningTools, isSubagentTool, entriesFromLog, applySettles, settleSubagent, toggleBlock, groupEntries, headerLine, taskLine, footerLine, subagentSection, runningSubagents, currentActivity, type Span } from './transcript.js';
import { entryLines, appendTextChunk, flowTips, wrap, spinner, cellSafe, type Entry, type Line, type Seg } from './lines.js';
import { LOGO, LOGO_ASCII, NAME, VERSION, COMMAND, PACKAGE_ROOT } from '../brand.js';
import { Harness, errorText, ImageInputError, RestartRecovered, webStatus, childAgentCap, soloAgent, type PermissionAsk, type PlanReview } from '../harness.js';
import { MODES, getMode, nextMode, effortLabel, presetFor, SANDBOX_PROFILES, type ModeDef } from '../modes.js';
import { listSessions, resumeCandidates, ensureWorkspaces, findSession, sessionFile, renameSession, deleteSession, exportMarkdown, sessionMessages, sessionUsage, writeExport, localStamp } from '../sessions.js';
import { extraMessages, readSyncLog, watchPath, type SyncMessage } from '../sync.js';
import { copyToClipboard } from '../commands.js';
import { readFileSync, watch } from 'node:fs';
import { join, resolve as resolvePath } from 'node:path';
import { parseTarget, reasoningLabel, reasoningFor, targetCost, modelsFor, searchModels, defaultModelFor, fetchOpenRouterModels, isVisionModel, imageRoute, checkImageSupport, wireModel, variantSkipped, formatTarget, type FallbackTarget, type ModelHit } from '../models.js';
import { describeFallback } from '../commands.js';
import { subagentPlan, describePlan } from '../subagents.js';
import { loadConfig, saveConfig, applySetting, findSetting, settingValue, loadProjectConfig, projectConfigTarget, saveProjectConfig, withProject, effectiveConfig, projectFileOf, projectWarningsOf, PROJECT_FIELDS, ROUTING_VARIANTS, saveKey, resolveKey, maskKey, paths, keyEnvFor, findEnvKeys, modelFile, readSharedSelection, type BsConfig, type ProviderId, type EnvKeyHit } from '../config.js';
import { PRESETS, preset, validProviderName, listEndpointModels, listEndpointModelInfo, validateOpenRouterKey, looksLikeOpenRouterKey } from '../providers.js';
import { loadImage, clipboardImage, extractImageRefs, describeAttachment, cleanPath, isImagePath, type ImageAttachment } from '../images.js';
import { startupNotice, checkStatus } from '../update.js';
import { existsSync } from 'node:fs';
import { listSkills } from '../skills.js';
import { CREDITS_TEXT } from '../credits.js';
import { currentPaste } from './paste.js';
import { termEvents, mouseActive, setMouse, type TermEvent } from './mouse.js';
import { KEYMAP, blockAtClick, clickOffset, cursorRow, promptWindow, deleteWordBefore, deleteLineBefore, footerHints, historyKey, scrollToShow, stepIndex, ESC_ESC_MS, type Focus } from './keymap.js';

interface PickItem { label: string; value: string; hint?: string; color?: string; group?: boolean }
/** Safety dialogs ignore keys for this long after they open, so input typed before they appeared cannot answer them. */
export const DIALOG_ARM_MS = 600;
/** A typed or pasted chunk in an input dialog: text up to the first Enter in the chunk is kept and submitted
 *  (a paste of "key\r" or a fast type+Enter); anything after that Enter is dropped, never typed into the next screen. */
export function inputDialogChunk(value: string, ch: string): { submit: string } | { value: string } {
  const nl = ch.search(/[\r\n]/);
  return nl >= 0 ? { submit: (value + ch.slice(0, nl)).trim() } : { value: value + ch };
}
/** Permission and picker dialogs act on single keys only: a pasted chunk ("y\r…", "a\r") is never a hotkey or an Enter. */
export function isDialogKeyChunk(ch: string, key: { return?: boolean }): boolean { return !!key.return || ch.length <= 1; }
const armAt = () => Date.now() + DIALOG_ARM_MS;
/** B42 (v0.2.14): "allow always" takes a second step, "Allow always for this session? y/N", No preselected. It arms
 *  like a new dialog, so keys typed right after the 'a' ("a" … "dd a test") are text, never the confirm. */
type PermOpt = PermissionAsk['options'][number];
interface AlwaysConfirm { optionId: string; yes: boolean; fromKey: boolean; armAt: number }
// B45: the approval dialog has one footer line, one hint per state, short enough for 80 columns (76 inside the box).
// Notes say only what happened; the footer alone says what to press next, so the two never disagree.
export function permFooter(state: { confirm: boolean; typed: boolean; inputEmpty: boolean }): string {
  if (state.confirm) return 'y / n · or ↑↓ then Enter (No is selected) · Esc back · other keys type';
  if (!state.inputEmpty) return 'Enter queues your text (it does not answer) · Esc reject';
  if (state.typed) return 'you typed: press ↑↓ first, then y / a / n or Enter · Esc reject';
  return 'y / a / n · or ↑↓ then Enter · Esc reject · other keys type';
}

type Modal =
  | { type: 'picker'; title: string; items: PickItem[]; index: number; onPick: (v: string) => void; body?: string; onCancel?: () => void; armAt?: number; dashboard?: boolean }
  | { type: 'permission'; ask: PermissionAsk; index: number; armAt?: number; waiting?: number; typed?: boolean; note?: string; confirm?: AlwaysConfirm }
  | { type: 'text'; title: string; lines: Line[]; offset: number }
  | { type: 'input'; title: string; hint: string; value: string; secret: boolean; onSubmit: (v: string) => void; body?: string[]; error?: string; busy?: boolean; onCancel?: () => void };

interface Queued { text: string; images: ImageAttachment[] }

/** Slash commands, named as in the reference CLI. Hidden aliases are accepted but not listed. */
export const COMMANDS: { name: string; desc: string }[] = [
  { name: '/help', desc: 'commands and keys' },
  { name: '/changelog', desc: 'what changed in each version' },
  { name: '/plan', desc: 'plan mode (read-only); /plan <task> plans it' },
  { name: '/ask', desc: 'ask mode: asks (y/a/n) before file edits and shell commands (alias /default)' },
  { name: '/auto', desc: 'toggle auto mode (workspace-write, auto-approve)' },
  { name: '/dont-ask', desc: 'dont-ask mode: anything that would ask is declined' },
  { name: '/always-approve', desc: 'toggle always-approve (no sandbox, no approvals)' },
  { name: '/model', desc: 'choose the model (saved as default; --session: this session only)' },
  { name: '/provider', desc: 'switch provider, or add one (OpenRouter, OpenAI, Together, Ollama, any URL)' },
  { name: '/mode', desc: 'pick or set the permission mode (/mode plan, /mode ask, …)' },
  { name: '/effort', desc: 'reasoning effort for the current model (--session: this session only)' },
  { name: '/variant', desc: 'OpenRouter routing for paid models: /variant nitro|floor|exacto|off' },
  { name: '/fallback', desc: 'models tried on 429/unavailable: /fallback a,b | none | default' },
  { name: '/subagents', desc: 'subagent models: /subagents inherit | <model> | options [name=model|note; …] [--session|--project]' },
  { name: '/subagent-effort', desc: 'subagent effort: /subagent-effort inherit | <level> | options [name=level|note; …] [--session|--project]' },
  { name: '/max-agents', desc: 'most agents at once counting the main one: /max-agents <n> | off [--session|--project]' },
  { name: '/resume', desc: 'resume a saved session in this folder' },
  { name: '/new', desc: 'start a fresh session' },
  { name: '/compact', desc: 'summarize the conversation to free context' },
  { name: '/context', desc: 'context window use, sandbox and network state' },
  { name: '/copy', desc: 'copy an answer: /copy [N] [file] (N back from the last; file writes it)' },
  { name: '/export', desc: 'save the transcript as markdown: /export [file]' },
  { name: '/history', desc: 'prompts sent in this session' },
  { name: '/recap', desc: 'ask the agent for a recap of the session' },
  { name: '/rename', desc: 'rename this session: /rename <title>' },
  { name: '/delete', desc: 'delete this session and start fresh' },
  { name: '/session-info', desc: 'id, file, model, mode and usage of this session' },
  { name: '/usage', desc: 'token usage per turn' },
  { name: '/view-plan', desc: 'show the current plan' },
  { name: '/settings', desc: 'settings: keys, provider, model, mode, sandbox, network' },
  { name: '/login', desc: 'add or replace your OpenRouter key' },
  { name: '/logout', desc: 'remove the saved OpenRouter key' },
  { name: '/mcps', desc: 'configured MCP servers' },
  { name: '/doctor', desc: 'sandbox, network and key checks for this session' },
  { name: '/release-notes', desc: 'what changed in this version' },
  { name: '/image', desc: 'attach an image: /image <path>, or the clipboard (Ctrl+V)' },
  { name: '/skills', desc: 'bundled and user skills' },
  { name: '/transcript', desc: 'the whole conversation in a scrollable viewer' },
  { name: '/find', desc: 'search the conversation: /find <text>' },
  { name: '/queue', desc: 'prompts queued behind the running turn' },
  { name: '/privacy', desc: 'what leaves this computer, and where it goes' },
  { name: '/docs', desc: 'bundled docs: /docs [readme|commands|security|changelog]' },
  { name: '/tutorial', desc: 'quick tips' },
  { name: '/shortcuts', desc: 'every key and mouse action (Ctrl+.)' },
  { name: '/dashboard', desc: 'full-screen agent list (Ctrl+\\)' },
  { name: '/fullscreen', desc: 'agent list fills the screen' },
  { name: '/minimal', desc: 'agent list as a short panel' },
  { name: '/rewind', desc: 'leave this chat for a fresh one; the saved log stays' },
  { name: '/mouse', desc: 'turn mouse capture on / off (off: the terminal selects text)' },
  { name: '/quit', desc: 'exit' },
];
/** Width of the command-name column: longest name plus a gap, so names never run into descriptions. */
const CMD_W = Math.max(...COMMANDS.map((c) => c.name.length)) + 2;
/** Commands handled but not listed in the menu. */
export const HIDDEN_COMMANDS = ['/about', '/thinking', '/update'];
/** B30: a typed command that exactly names a command runs as typed; the menu never swaps it for a longer one. */
export const isExactCommand = (x: string): boolean => COMMANDS.some((c) => c.name === x) || !!COMMAND_ALIASES[x] || HIDDEN_COMMANDS.includes(x);
/** Accepted spellings that map onto the commands above. */
export const COMMAND_ALIASES: Record<string, string> = {
  '/?': '/help', '/m': '/model', '/models': '/model', '/clear': '/new', '/exit': '/quit', '/q': '/quit', '/config': '/settings', '/prefs': '/settings', '/keys': '/settings',
  '/cost': '/usage', '/title': '/rename', '/summarize': '/recap', '/changelog': '/release-notes', '/credits': '/about', '/providers': '/provider', '/img': '/image',
  '/yolo': '/always-approve', '/default': '/ask', '/dontask': '/dont-ask', '/normal': '/ask', '/mcp': '/mcps', '/info': '/session-info',
  '/log': '/transcript', '/howto': '/docs', '/guides': '/docs', '/tour': '/tutorial', '/onboarding': '/tutorial',
  '/home': '/new', '/welcome': '/new', '/show-plan': '/view-plan', '/plan-view': '/view-plan', '/terminal-setup': '/doctor', '/terminal-check': '/doctor', '/terminal-info': '/doctor',
  '/fallbacks': '/fallback', '/subagent': '/subagents', '/subagent-model': '/subagents', '/subeffort': '/subagent-effort',
  '/maxagents': '/max-agents', '/concurrency': '/max-agents', '/parallel': '/max-agents', '/parallel-agents': '/max-agents',
  '/agents-dashboard': '/dashboard', '/sessions': '/dashboard', '/status': '/session-info', '/keys-help': '/shortcuts', '/keybindings': '/shortcuts', '/preferences': '/settings',
  '/undo': '/rewind', '/fork': '/new', '/memory': '/recap', '/remember': '/recap', '/plugins': '/skills', '/hooks': '/doctor', '/marketplace': '/skills',
};
/** Bundled docs for /docs. */
const DOCS: Record<string, string> = { readme: 'README.md', commands: 'COMMANDS.md', security: 'SECURITY.md', changelog: 'CHANGELOG.md', credits: 'CREDITS.md' };
/** Text of one entry, for /find and /transcript. */
function entryText(e: Entry): string {
  switch (e.kind) {
    case 'user': case 'assistant': case 'thought': case 'notice': return e.text;
    case 'tool': return `${e.title}\n${e.input ?? ''}\n${e.output}`;
    case 'plan': return e.items.map((i) => i.content).join('\n');
    case 'status': return e.text;
  }
}

/** "value --project" → ["value", true]. */
/** B40: `--session` = change this session only; the global config is left alone. */
export function sessionArg(arg: string): [string, boolean] {
  const session = /(^|\s)--session(\s|$)/.test(arg);
  return [arg.replace(/(^|\s)--session(?=\s|$)/g, ' ').trim(), session];
}
function projectArg(arg: string): [string, boolean] {
  const project = /(^|\s)--project(\s|$)/.test(arg);
  return [arg.replace(/(^|\s)--project(?=\s|$)/g, ' ').trim(), project];
}
function describePlanSafe(cfg: BsConfig): string[] {
  try { return describePlan(subagentPlan(cfg)); } catch (e) { return [`invalid: ${(e as Error).message}`]; }
}

function gitBranch(cwd: string): string {
  try { return execSync('git rev-parse --abbrev-ref HEAD', { cwd, stdio: ['ignore', 'pipe', 'ignore'] }).toString().trim(); } catch { return ''; }
}
function tildify(p: string): string { const h = homedir(); return p.startsWith(h) ? '~' + p.slice(h.length) : p; }

function SegLine({ line, width }: { line: Line; width: number }) {
  if (!line.length) return <Text> </Text>;
  return (
    <Text wrap="truncate-end">
      {line.map((s, i) => (
        <Text key={i} color={s.c} backgroundColor={s.bg} bold={s.b} dimColor={s.d} italic={s.i} underline={s.u}>{cellSafe(s.t).replace(/\n/g, " ")}</Text>
      ))}
    </Text>
  );
  void width;
}

export interface AppProps { /** Alternate-screen mode: the app owns every row (see screen.ts). */ fullscreen?: boolean; cfg: BsConfig; cwd: string; initialPrompt?: string; initialImages?: ImageAttachment[]; resume?: string; ascii?: boolean; noPlan?: boolean; savedAlwaysApprove?: string; yoloFlag?: string; started?: Harness; /** Mouse reporting is on (alt screen, not BS_NO_MOUSE): clicks and the wheel reach the app. */ mouse?: boolean }

/** Session-log rows → entries: one finished tool row per call (never its JSON), none for calls already shown. */
function entriesFrom(messages: SyncMessage[], shown: readonly Entry[] = []): Entry[] {
  return entriesFromLog(messages, shown).map((e) => {
    if (e.kind !== 'assistant') return e;
    const m = messages.find((x) => x.role === 'assistant' && x.text === e.text);
    return m ? { ...e, mid: m.id } : e;
  });
}

export function App({ fullscreen, cfg: initialCfg, cwd, initialPrompt, initialImages, resume, ascii, noPlan, savedAlwaysApprove, yoloFlag, started, mouse }: AppProps) {
  const { exit } = useApp();
  const { stdout } = useStdout();
  const [size, setSize] = useState({ cols: stdout.columns || 100, rows: stdout.rows || 30 });
  const [cfg, setCfg] = useState<BsConfig>(initialCfg);
  const cfgRef = useRef(cfg);
  cfgRef.current = cfg;
  // `--resume` paints the saved chat on the very first frame, not the home card (the backend boots behind it).
  const [entries, setEntries] = useState<Entry[]>(() => {
    const file = resume ? sessionFile(resume) : undefined;
    if (!file) return [];
    try { const { messages, settles } = readSyncLog(file); return applySettles(entriesFrom(messages), settles); } catch { return []; }
  });
  const [input, setInput] = useState('');
  const [cursor, setCursor] = useState(0);
  const [history, setHistory] = useState<string[]>([]);
  const [histIdx, setHistIdx] = useState(-1);
  const [busy, setBusy] = useState(false);
  const [phase, setPhase] = useState<'starting' | 'ready' | 'error' | 'setup'>('starting');
  const [modal, setModal] = useState<Modal | null>(null);
  const modalRef = useRef<Modal | null>(null); modalRef.current = modal;
  /** A first-key y / a / n waiting out the approval key window (a pending answer, not yet sent). */
  const hotRef = useRef<{ ask: PermissionAsk; ch: string; timer: ReturnType<typeof setTimeout> } | null>(null);
  useEffect(() => () => { if (hotRef.current) clearTimeout(hotRef.current.timer); }, []);
  const permQueue = useRef<PermissionAsk[]>([]);
  // default_selected_permission: preselect the first deny row instead of the first allow row.
  const permModal = (ask: PermissionAsk): Modal => {
    const deny = cfgRef.current.defaultSelectedPermission === 'deny' ? ask.options.findIndex((o) => o.kind.startsWith('reject')) : -1;
    return { type: 'permission', ask, index: Math.max(0, deny), armAt: armAt(), waiting: permQueue.current.length };
  };
  const nextPerm = (): Modal | null => { const n = permQueue.current.shift(); return n ? permModal(n) : null; };
  const [tick, setTick] = useState(0);
  const [usage, setUsage] = useState<{ used: number; size: number } | null>(null);
  // Chat scroll position lives in a ref (it is re-synced against the transcript's row count on every render);
  // `scrollChat` applies a scroll action and re-renders.
  const scrollRef = useRef<ScrollState>(SCROLL_START);
  const [, setScrollTick] = useState(0);
  const bodyHRef = useRef(10);
  const scrollChat = useCallback((f: (s: ScrollState, h: number) => ScrollState) => {
    const next = f(scrollRef.current, bodyHRef.current);
    if (next !== scrollRef.current) { scrollRef.current = next; setScrollTick((t) => t + 1); }
  }, []);
  const usageRef = useRef<{ used: number; size: number } | null>(null);
  /** Ctrl+E / /thinking: expand every thought and tool group. */
  const [showThinking, setShowThinking] = useState(false);
  /** Ids of expanded transcript blocks (see transcript.ts). The input layer flips them with `toggleBlockId`. */
  const [expanded, setExpanded] = useState<ReadonlySet<string>>(() => new Set());
  const toggleBlockId = useCallback((id: string) => setExpanded((s) => toggleBlock(s, id)), []);
  const [subsOpen, setSubsOpen] = useState(true);
  /** When the model last did something visible: a new thought's "Thought for Ns" counts from here. */
  const lastActivity = useRef(Date.now());
  const turnStart = useRef(Date.now());
  // r20 navigation: which pane has the keyboard, the selected chat block (a transcript.ts block id), a transient hint.
  const [focus, setFocus] = useState<Focus>('prompt');
  const [sel, setSel] = useState<string | null>(null);
  const [toast, setToast] = useState<{ text: string; until: number } | null>(null);
  const escAt = useRef(0);
  const stash = useRef<string | null>(null);
  const histDraft = useRef('');
  const [dropIdx, setDropIdx] = useState(0);
  const [lastCtrlC, setLastCtrlC] = useState(0);
  const [queue, setQueue] = useState<Queued[]>([]);
  const [qIndex, setQIndex] = useState(-1);
  const skipDrain = useRef(false);
  const [pending, setPending] = useState<ImageAttachment[]>(initialPrompt ? [] : initialImages ?? []);
  const harness = useRef<Harness | null>(null);
  const edits = useRef(new EditTracker(cwd));
  const persistRef = useRef<(c: BsConfig) => void>(() => undefined);
  const branch = useMemo(() => gitBranch(cwd), [cwd]);
  const mode = getMode(cfg.mode);

  useEffect(() => {
    const onResize = () => setSize({ cols: stdout.columns, rows: stdout.rows });
    stdout.on('resize', onResize);
    return () => { stdout.off('resize', onResize); };
  }, [stdout]);

  // Background subagents outlive the turn: keep their spinner and timer moving while idle.
  const subsLive = useMemo(() => runningSubagents(entries).length > 0, [entries]);
  useEffect(() => {
    if (!busy && phase !== 'starting' && !subsLive) return;
    const t = setInterval(() => setTick((x) => x + 1), busy || phase === 'starting' ? 100 : 500);
    return () => clearInterval(t);
  }, [busy, phase, subsLive]);

  const notice = useCallback((text: string, level: 'info' | 'warn' | 'error' = 'info') => {
    setEntries((es) => [...es, { kind: 'notice', text, level }]);
  }, []);

  const onUpdate = useCallback((u: acp.SessionNotification['update']) => {
    const any = u as Record<string, any>;
    switch (u.sessionUpdate) {
      case 'agent_message_chunk':
      case 'agent_thought_chunk': {
        const kind = u.sessionUpdate === 'agent_message_chunk' ? 'assistant' : 'thought';
        const text = any.content?.type === 'text' ? String(any.content.text) : '';
        if (!text) return;
        const mid = typeof any.messageId === 'string' ? any.messageId : undefined;
        const now = Date.now(), since = lastActivity.current;
        lastActivity.current = now;
        setEntries((es) => {
          let i = es.length - 1;
          while (i >= 0 && es[i].kind !== kind) i--;
          const prev = i >= 0 ? es[i] : undefined;
          if (prev && 'text' in prev && prev.text && (text === prev.text || text.startsWith(prev.text) || prev.text.startsWith(text))) {
            if (text.startsWith(prev.text) && text !== prev.text) return es.map((e, n) => n === i && 'text' in e ? { ...e, text, open: false } : e);
            return es;
          }
          const next = appendTextChunk(es, kind, text, mid, { at: now, since });
          return kind === 'assistant' ? dropLogEchoes(next) : next;
        });
        return;
      }
      case 'user_message_chunk': {
        const text = any.content?.type === 'text' ? String(any.content.text) : '';
        // "Background subagent <id> finished…" settles that subagent's row instead of showing as a prompt.
        if (text) setEntries((es) => {
          const settled = settleSubagent(es, text, Date.now());
          if (settled) return settled;
          const last = [...es].reverse().find((e) => e.kind === 'user');
          const shown = last && last.kind === 'user' ? last.text.replace(/\n\[image\][\s\S]*$/, '').trim() : '';
          if (shown && (shown === text.trim() || shown.startsWith(text.trim()) || text.trim().startsWith(shown))) return es;
          return [...es, { kind: 'user', text, at: Date.now() }];
        });
        return;
      }
      case 'tool_call': {
        // Snapshot the target file now, before the harness writes it.
        edits.current.start(any.toolCallId, String(any.title ?? ''), any.rawInput);
        const out = toolText(any.content);
        setEntries((es) => applyToolCall(es.map((e) => (e.kind === 'assistant' || e.kind === 'thought') && e.open ? { ...e, open: false } : e),
          { kind: 'tool', id: any.toolCallId, title: any.title ?? '', toolKind: any.kind, status: any.status ?? 'in_progress', output: out, rawInput: any.rawInput, at: Date.now() }));
        lastActivity.current = Date.now();
        return;
      }
      case 'tool_call_update': {
        const diff = any.status === 'completed' ? edits.current.finish(any.toolCallId) : undefined;
        if (any.status === 'failed') edits.current.drop(any.toolCallId);
        const done = any.status === 'completed' || any.status === 'failed';
        if (done) lastActivity.current = Date.now();
        setEntries((es) => { let last = -1; es.forEach((e, i) => { if (e.kind === 'tool' && e.id === any.toolCallId && !e.stale) last = i; }); return es.map((e, i) => i === last && e.kind === 'tool'
          ? { ...e, status: any.status ?? e.status, title: any.title ?? e.title, output: any.content ? toolText(any.content) || e.output : e.output, ...(diff ? { diff } : {}),
            ...(any.rawInput && !e.rawInput ? { rawInput: any.rawInput } : {}), ...(done ? { endAt: Date.now() } : {}) }
          : e); });
        return;
      }
      case 'plan': {
        const items = (any.entries ?? []).map((x: any) => ({ content: String(x.content), status: String(x.status) }));
        setEntries((es) => {
          const i = es.map((e) => e.kind).lastIndexOf('plan');
          const lastUser = es.map((e) => e.kind).lastIndexOf('user');
          if (i >= 0 && i > lastUser) return es.map((e, j) => j === i ? { kind: 'plan', items } : e);
          return [...es, { kind: 'plan', items }];
        });
        return;
      }
      case 'usage_update': {
        if (typeof any.used === 'number') {
          const size = any.size ?? 0;
          const prev = usageRef.current;
          const pct = (n: number, d: number) => (d ? Math.round((n / d) * 100) : 0);
          const before = prev ? pct(prev.used, prev.size) : 0, now = pct(any.used, size);
          // Crossing 80% and a big drop (the harness compacted) both get a one-line status.
          if (before < 80 && now >= 80) setEntries((es) => [...es, { kind: 'status', text: `Context ${now}% full. Compacting soon…`, at: Date.now() }]);
          else if (prev && before >= 50 && now < before - 25) setEntries((es) => [...es, { kind: 'status', text: `Context compacted: ${before}% → ${now}%`, at: Date.now() }]);
          usageRef.current = { used: any.used, size };
          setUsage(usageRef.current);
        }
        return;
      }
      default:
        return;
    }
  }, []);

  const attach = useCallback((h: Harness) => {
    h.on('update', onUpdate);
    h.on('notice', (t: string, l: 'info' | 'warn' | 'error') => notice(t, l));
    h.on('subagentPick', (id: string, label: string) => setEntries((es) => es.map((e) => e.kind === 'tool' && e.id === id ? { ...e, subLabel: label } : e)));
    h.on('retry', (r: { failed: string; next: string; reason: string; cleanContext: boolean }) => setEntries((es) => {
      // Grey out everything the failed attempt produced since the last user message, then mark the cut.
      let lastUser = -1;
      es.forEach((e, i) => { if (e.kind === 'user') lastUser = i; });
      const partial = es.slice(lastUser + 1).filter((e) => e.kind !== 'notice').length;
      const marked = es.map((e, i) => i > lastUser && e.kind !== 'notice'
        ? { ...e, stale: true, ...(e.kind === 'assistant' || e.kind === 'thought' ? { open: false } : {}), ...(e.kind === 'tool' && e.status === 'in_progress' ? { status: 'cancelled' } : {}) } as Entry
        : e);
      // Nothing streamed yet: the "falling back" notice already says it all.
      if (!partial) return es;
      return [...marked, { kind: 'notice', level: 'warn', text: `↻ retrying on ${r.next}: the greyed-out output above is from ${r.failed}'s failed attempt and was discarded${r.cleanContext ? ' (also removed from the model\'s context)' : ''}` }];
    }));
    // Asks queue: one dialog per request (main agent or subagent), each answered on its own.
    h.on('permission', (ask: PermissionAsk) => {
      setModal((m) => {
        if (m?.type === 'permission' && m.ask !== ask) { permQueue.current.push(ask); return { ...m, waiting: permQueue.current.length }; }
        return permModal(ask);
      });
    });
    h.on('permission-closed', (id: string) => {
      permQueue.current = permQueue.current.filter((a) => a.id !== id);
      setModal((m) => m?.type === 'permission' && m.ask.id === id ? nextPerm() : m?.type === 'permission' ? { ...m, waiting: permQueue.current.length } : m);
    });
    // The agent called exit_plan_mode in PLAN: show its plan with the same yes/no box as Shift+Tab.
    h.on('plan-review', (r: PlanReview) => {
      const ask = getMode('ask');
      const pick = (yes: boolean) => {
        setModal(null);
        r.resolve(yes);
        if (!yes) notice('still in plan mode; the agent stopped so you can reply with changes');
      };
      setModal({
        type: 'picker', title: `The agent finished its plan. Leave plan mode for ${ask.label}? (${ask.blurb})`, index: 0, body: r.plan, armAt: armAt(),
        items: [
          { label: `Yes, switch to ${ask.label}`, value: 'yes', hint: 'the agent carries out the plan now', color: MODE_COLOR.ask },
          { label: 'No, stay in PLAN', value: 'no', hint: 'read-only; reply with feedback', color: MODE_COLOR.plan },
        ],
        onPick: (v) => pick(v === 'yes'),
        onCancel: () => pick(false),
      });
    });
    h.on('mode', (m: ModeDef) => {
      setCfg((c) => { const next = { ...c, mode: m.id }; persistRef.current(next); return next; });
      notice(`plan approved; plan mode exited (confirmed) → ${m.label}: ${m.blurb}. The agent continues.`);
    });
    h.on('config', () => setCfg({ ...h.cfg }));
    h.on('exit', (code: number | null) => { setPhase('error'); setBusy(false); notice(`agent backend exited (code ${code}). Log: ${tildify(paths.logs)}/harness.log. /new restarts it.`, 'error'); });
  }, [onUpdate, notice]);

  const syncWatch = useRef<{ close(): void } | undefined>(undefined);
  const startedRef = useRef(started);
  const boot = useCallback(async (c: BsConfig, resumeId?: string, sessionCwd = cwd) => {
    setPhase('starting');
    const h = startedRef.current ?? new Harness({ ...c }, sessionCwd);
    startedRef.current = undefined;
    attach(h);
    harness.current = h;
    try {
      await h.boot(resumeId);
      (globalThis as any).__bsResumed = !!resumeId;
      syncWatch.current?.close();
      let watching = '';
      let fileWatch: { close(): void } | undefined;
      let wait: ReturnType<typeof setInterval> | undefined;
      const pull = (file: string) => {
        try {
          const { messages: log, settles } = readSyncLog(file);
          setEntries((cur) => {
            // Settle notices reach the parent only through the log, never as a streamed chunk.
            const es = applySettles(cur, settles);
            if (!es.length && resumeId) return applySettles(entriesFrom(log), settles);
            // Tool rows match by call id (entriesFrom drops calls already shown); prose matches by text.
            // A reply still streaming matches the log copy it starts, so the log copy is not added under it.
            const full = (e: Entry): string => {
              if (e.kind !== 'assistant' || !e.open || !e.text.trim()) return (e as { text: string }).text;
              return log.find((m) => m.role === 'assistant' && m.text.startsWith(e.text))?.text ?? e.text;
            };
            const shown = es.filter((e) => e.kind === 'user' || e.kind === 'assistant').map((e) => ({ role: e.kind, text: full(e) }));
            const extra = extraMessages(log.filter((m) => m.role !== 'tool'), shown);
            const tools = log.filter((m) => m.role === 'tool');
            const add = entriesFrom([...extra, ...tools].sort((a, b) => a.seq - b.seq), es);
            return add.length ? dropLogEchoes([...es, ...add]) : es;
          });
        } catch { /* a torn log must not take down the screen */ }
      };
      const arm = () => {
        const id = h.sessionId;
        if (!id || watching) return;
        const file = sessionFile(id);
        if (!file) return;
        watching = file;
        if (wait) clearInterval(wait);
        pull(file);
        fileWatch = watchPath(file, () => pull(file));
      };
      syncWatch.current = { close() { if (wait) clearInterval(wait); fileWatch?.close(); } };
      arm();
      if (!watching) { wait = setInterval(arm, 1000); wait.unref?.(); }
      setPhase('ready');
      setCfg({ ...h.cfg });
    } catch (err) {
      setPhase('error');
      notice(`could not start the agent backend: ${errorText(err)}`, 'error');
    }
  }, [attach, cwd, notice]);

  /** First run: one masked paste of an OpenRouter key, checked against openrouter.ai, saved 0600. */
  const askForKey = useCallback((then: () => void, onSkip?: () => void) => {
    const body = [
      `${NAME} needs one thing to start: an OpenRouter API key.`,
      'Free models need no credit. Get a key at https://openrouter.ai/keys',
      `It is saved to ${tildify(paths.keys)} (mode 0600) and sent only to openrouter.ai.`,
      'DeepSeek and other models run through this one key. No other account or login.',
    ];
    const open = (error?: string, busy = false) => setModal({
      type: 'input', title: 'Paste your OpenRouter key', hint: 'Enter saves · Esc skips (you can add it later with /login)', value: '', secret: true, body, error, busy,
      onCancel: () => { setModal(null); if (onSkip) return onSkip(); setPhase('setup'); notice(`no OpenRouter key yet: /login to add one, or set OPENROUTER_API_KEY`, 'warn'); },
      onSubmit: (val) => {
        const key = val.trim();
        if (!key) return open('paste a key first');
        setModal((m) => (m && m.type === 'input' ? { ...m, busy: true, error: undefined, hint: 'checking with openrouter.ai…' } : m));
        void validateOpenRouterKey(key).then((chk) => {
          if (!chk.ok && chk.status !== undefined) return open(`${chk.error}${looksLikeOpenRouterKey(key) ? '' : ' (OpenRouter keys start with sk-or-)'}. Try again.`);
          saveKey('openrouter', key);
          setModal(null);
          notice(chk.ok ? `OpenRouter key ok${chk.freeTier ? ' (free tier)' : ''} · saved to ${tildify(paths.keys)} (0600)` : `${chk.error}; key saved without checking`);
          then();
        });
      },
    });
    open();
  }, [notice]);

  const restartWithKeysRef = useRef<() => Promise<void>>(async () => undefined);
  /** One yes/no box for every key found in .env files that BS does not have yet. */
  const offerEnvImport = useCallback((hits: EnvKeyHit[], imported: () => void, declined: () => void) => {
    const list = hits.map((x) => `  ${x.name} → ${providerLabel(x.provider)}   (${tildify(x.file)}, ${maskKey(x.value)})`);
    setModal({
      type: 'picker', title: `Found ${hits.length} API key${hits.length > 1 ? 's' : ''} in .env files. ${NAME} does not use them unless you import them.`, index: 0,
      body: [...list, '', `Importing copies them into ${tildify(paths.keys)} (0600). The .env files are not changed.`].join('\n'),
      items: [
        { label: 'Import into the BS keys store', value: 'yes', hint: 'used from now on' },
        { label: 'Not now', value: 'no', hint: `later: ${COMMAND} login --import-env` },
      ],
      onPick: (v) => {
        setModal(null);
        if (v !== 'yes') { notice(`.env keys not imported; ${NAME} is not using them`); return declined(); }
        for (const x of hits) saveKey(x.provider, x.value);
        notice(`imported ${hits.map((x) => x.name).join(', ')} into ${tildify(paths.keys)} (0600)`);
        imported();
      },
      onCancel: () => { setModal(null); declined(); },
    });
  }, [notice]);

  useEffect(() => {
    const needOR = resolveKey('openrouter', initialCfg).source === 'none';
    const ownKey = initialCfg.provider !== 'openrouter' && resolveKey(initialCfg.provider, initialCfg).source !== 'none';
    // Keys found in .env files are never used silently: offer to import them into the BS keys store.
    const hits = findEnvKeys(initialCfg, cwd);
    const orHit = hits.find((x) => x.provider === 'openrouter');
    const ready = () => setPhase('ready');
    if (needOR && !ownKey && orHit) { setPhase('setup'); offerEnvImport(hits, ready, () => askForKey(ready)); }
    else if (needOR && !ownKey) { setPhase('setup'); askForKey(ready); }
    else { ready(); if (hits.length) offerEnvImport(hits, () => void restartWithKeysRef.current(), () => undefined); }
    // Update notice: cached, at most once a day, never blocks startup, silent on errors.
    void startupNotice(initialCfg).then((t) => { if (t) notice(t); }, () => undefined);
    return () => { void harness.current?.stop(); };
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  useEffect(() => {
    const file = modelFile();
    if (!file) return;
    const pull = () => {
      const sel = readSharedSelection();
      if (!sel || pinsRef.current.model) return;
      setCfg((c) => c.provider === sel.provider && c.model === sel.model ? c : { ...c, provider: sel.provider, model: sel.model });
    };
    const w = watchPath(file, pull);
    return () => w.close();
  }, []);

  // B40: model / effort picked with --session stay out of the global config until a plain pick saves them again.
  const pinsRef = useRef<{ model?: boolean; effort?: boolean }>({});
  /** Config fields set with --session: a later saved change of another setting keeps them. */
  const sessionFieldsRef = useRef(new Set<string>());
  const persist = useCallback((c: BsConfig) => {
    const saved = loadConfig();
    const pins = pinsRef.current;
    // Only session choices; per-project values (fallbacks, variant, subagents, vision) never leak into the user file.
    saveConfig({ ...saved, provider: pins.model ? saved.provider : c.provider, model: pins.model ? saved.model : c.model, mode: c.mode, effort: pins.effort ? saved.effort : c.effort, providers: c.providers, openrouterModels: c.openrouterModels });
  }, []);
  /** Where a TUI change went: the global config (default for later runs, headless too) or this session only. */
  const savedNote = useCallback((session: boolean) => session ? ' · this session only (global default unchanged)' : ` · saved as default (global config ${tildify(paths.config)}; --session for this session only)`, []);
  persistRef.current = persist;

  const runRef = useRef<(text: string, images?: ImageAttachment[], opts?: { vision?: FallbackTarget; again?: boolean }) => Promise<void>>(async () => undefined);
  /** The selected model cannot take (or is not confirmed to take) images: ask; never switch on our own. */
  const askImage = useCallback((text: string, images: ImageAttachment[], err: ImageInputError) => {
    const items: PickItem[] = [
      ...err.candidates.slice(0, 6).map((t) => ({ label: `Use ${formatTarget(t, '')} for this turn`, value: `v\u0000${t.provider}\u0000${t.model}`, hint: `${targetCost(t)} · then back to your model` })),
      { label: 'Send the text only', value: 'text', hint: `${images.length} image(s) dropped from this prompt` },
      { label: 'Cancel', value: 'cancel', hint: 'nothing is sent; the image stays attached' },
    ];
    setModal({ type: 'picker', title: 'Image not sent', body: err.message, items, index: 0, armAt: armAt(), onCancel: () => { setModal(null); setPending((p) => [...images, ...p]); notice('image prompt cancelled; nothing was sent'); }, onPick: (v) => {
      setModal(null);
      if (v === 'cancel') { setPending((p) => [...images, ...p]); notice('image prompt cancelled; nothing was sent'); return; }
      if (v === 'text') { void runRef.current(text, [], { again: true }); return; }
      const [, provider, model] = v.split('\u0000');
      void runRef.current(text, images, { vision: { provider, model }, again: true });
    } });
  }, [notice]);

  const parkTimer = useRef<ReturnType<typeof setTimeout> | undefined>(undefined);
  const parked = useRef<Promise<void>>(Promise.resolve());
  const runGen = useRef(0);
  const turn = useRef<Promise<unknown>>(Promise.resolve());
  // A turn is the body of runTurn. It waits for the turn before it, which run() claims synchronously: a boot can take
  // seconds, and a message sent meanwhile must not reach the backend while this turn is still in flight.
  const runTurn = useCallback(async (text: string, images: ImageAttachment[], opts: { vision?: FallbackTarget; again?: boolean; force?: boolean }, job: Promise<unknown>) => {
    const gen = ++runGen.current;
    if (parkTimer.current) clearTimeout(parkTimer.current);
    await parked.current;
    if (gen !== runGen.current) return;
    if (!opts.force) await job.catch(() => undefined);
    if (gen !== runGen.current) return;
    // The turn before this one set its park timer when it ended, after the clear above: clear it again, or the
    // backend is stopped 8 s later in the middle of this turn ("ACP connection closed").
    if (parkTimer.current) clearTimeout(parkTimer.current);
    await parked.current;
    // The message shows the moment it is sent, before the backend is up (a cold start or a slow API took seconds).
    scrollChat((s) => toBottom(s));
    if (!opts.again) setEntries((es) => [...es, { kind: 'user', at: Date.now(), text: images.length ? `${text}\n${images.map((i) => `[image] ${describeAttachment(i)}`).join('\n')}` : text }]);
    else if (!images.length) notice('sending the text only', 'info');
    if (!harness.current?.conn) await boot(cfg, harness.current?.sessionId);
    const h = harness.current;
    if (!h) return;
    turnStart.current = lastActivity.current = Date.now();
    setBusy(true);
    let asked = false;
    const done = (async () => {
    try {
      if (images.length && !opts.vision) await checkImageSupport(h.cfg.provider, h.cfg.model, h.cfg).catch(() => undefined);
      const r = await h.prompt(text, images, { vision: opts.vision });
      if (r.stopReason === 'cancelled') notice('interrupted', 'info');
      else if (r.stopReason === 'max_tokens') notice('stopped: output token limit reached', 'warn');
      else if (r.stopReason === 'refusal') notice('the model refused this request', 'warn');
    } catch (err) {
      if (err instanceof ImageInputError) { asked = true; askImage(text, images, err); }
      else notice(`${errorText(err)}  ·  /model to switch, /login to check keys`, 'error');
    } finally {
      if (gen !== runGen.current) return;
      setEntries((es) => settleRunningTools(es.map((e) => (e.kind === 'assistant' || e.kind === 'thought') && e.open ? { ...e, open: false } : e), Date.now()));
      setBusy(false);
      setCfg({ ...h.cfg });
      void asked;
      // ponytail: 8s. A follow-up reuses the process; otherwise it leaves RAM.
      parkTimer.current = setTimeout(() => { parked.current = h.stop().then(() => setPhase('ready')); }, 8000);
    }
    })();
    turn.current = done;
    return done;
  }, [notice, askImage, boot, cfg]);
  const run = useCallback((text: string, images: ImageAttachment[] = [], opts: { vision?: FallbackTarget; again?: boolean; force?: boolean } = {}) => {
    let release!: () => void;
    const claimed = new Promise<void>((r) => { release = r; });
    const job = turn.current;
    turn.current = claimed;
    return runTurn(text, images, opts, job).finally(release);
  }, [runTurn]);
  runRef.current = run;

  /**
   * Change a routing setting from a slash command: user file, or the project's .bs/config.json with
   * --project. Applies to the live session (restarting the backend when the patch changes).
   */
  const unsetSetting = useCallback((key: string, project: boolean) => {
    const def = findSetting(key);
    if (!def) return;
    sessionFieldsRef.current.delete(def.field);
    if (project) {
      const pc = loadProjectConfig(cwd);
      if (pc.file) { const values = { ...pc.values } as Record<string, unknown>; delete values[def.field]; saveProjectConfig(pc.file, values); }
    } else { const u = loadConfig(); delete (u as any)[def.field]; saveConfig(u); }
    const eff = effectiveConfig(cwd);
    const next: BsConfig = { ...cfgRef.current };
    if ((eff as any)[def.field] === undefined) delete (next as any)[def.field]; else (next as any)[def.field] = (eff as any)[def.field];
    setCfg(next);
    if (harness.current) { if ((next as any)[def.field] === undefined) delete (harness.current.cfg as any)[def.field]; else (harness.current.cfg as any)[def.field] = (next as any)[def.field]; }
    notice(`${def.key} → default${def.key === 'fallback_models' ? ` (${describeFallback(next)})` : ''}`);
  }, [cwd, notice]);
  /** A backend restart failed: say what BS did about it (reverted, new session) or that the backend is down. */
  const restartFailed = useCallback((h: Harness, what: string, e: unknown) => {
    if (e instanceof RestartRecovered) { setPhase('ready'); notice(`${what}: backend restart failed: ${e.message}`, 'warn'); return; }
    setPhase(h.conn && h.sessionId ? 'ready' : 'error');
    notice(`${what}: backend restart failed: ${errorText(e)}${h.conn ? '' : ' · the backend is down: /model or /login, or restart BS'}`, 'error');
  }, [notice]);
  const runCommandRef = useRef<(line: string) => void>(() => undefined);

  const changeSetting = useCallback((key: string, value: string, project: boolean, restart: boolean, session = false) => {
    const def = findSetting(key);
    if (!def) return;
    // Snapshot for a revert if the backend cannot restart with the new value.
    const before = { user: loadConfig(), project: loadProjectConfig(cwd), cfg: { ...cfgRef.current } };
    let sessionCfg: BsConfig | undefined;
    try {
      if (session) {
        // B40: this session only: apply to the live config, write nothing.
        sessionCfg = { ...cfgRef.current };
        applySetting(sessionCfg, key, value);
      } else if (project) {
        const pc = loadProjectConfig(cwd);
        const file = pc.file ?? projectConfigTarget(cwd);
        const values = { ...pc.values } as Record<string, unknown>;
        const base = { ...loadConfig(), ...values } as BsConfig;
        applySetting(base, key, value);
        if ((base as any)[def.field] === undefined) delete values[def.field]; else values[def.field] = (base as any)[def.field];
        const note = saveProjectConfig(file, values);
        if (note) notice(note.replace(file, tildify(file)), 'info');
      } else {
        const u = loadConfig();
        applySetting(u, key, value);
        saveConfig(u, { set: [def.field] });
      }
    } catch (e) { notice(errorText(e), 'warn'); return; }
    const eff = sessionCfg ?? effectiveConfig(cwd);
    const next: BsConfig = { ...cfgRef.current };
    if (session) sessionFieldsRef.current.add(def.field); else sessionFieldsRef.current.delete(def.field);
    for (const f of PROJECT_FIELDS) { if (!session && sessionFieldsRef.current.has(f)) continue; if ((eff as any)[f] === undefined) delete (next as any)[f]; else (next as any)[f] = (eff as any)[f]; }
    try { subagentPlan(next); } catch (e) { if (!session) { if (project) { if (before.project.file) saveProjectConfig(before.project.file, before.project.values as Record<string, unknown>); } else saveConfig(before.user); } notice(errorText(e), 'warn'); return; }
    setCfg(next);
    cfgRef.current = next;
    const shown = settingValue(next, def);
    const where = session ? ' · this session only (global default unchanged)' : project ? ` [project ${tildify(projectConfigTarget(cwd))}]` : ` · saved as default (global config ${tildify(paths.config)}; --session for this session only)`;
    notice(`${def.key} → ${shown === undefined ? '(unset)' : typeof shown === 'string' ? shown || '(none)' : JSON.stringify(shown)}${where}${!project && !session && projectFileOf(eff) && (loadProjectConfig(cwd).values as Record<string, unknown>)[def.field] !== undefined ? ' · this project overrides it' : ''}`);
    if (key === 'model_variant' && next.modelVariant) { const skip = variantSkipped(next.provider, next.model, next.modelVariant); if (skip) notice(`note: ${skip}`, 'warn'); }
    const h = harness.current;
    if (!h) return;
    for (const f of PROJECT_FIELDS) { if ((next as any)[f] === undefined) delete (h.cfg as any)[f]; else (h.cfg as any)[f] = (next as any)[f]; }
    if (restart) {
      setPhase('starting');
      const revert = () => {
        if (session) { /* nothing was written */ }
        else if (project) { if (before.project.file) saveProjectConfig(before.project.file, before.project.values as Record<string, unknown>); }
        else saveConfig(before.user);
        for (const f of PROJECT_FIELDS) { if ((before.cfg as any)[f] === undefined) delete (h.cfg as any)[f]; else (h.cfg as any)[f] = (before.cfg as any)[f]; }
        setCfg(before.cfg);
      };
      h.restart(undefined, { revert }).then(() => { setPhase('ready'); notice(`↻ backend restarted for ${def.key}; session resumed`); }, (e) => restartFailed(h, def.key, e));
    }
  }, [cwd, notice]);

  // Drain queued prompts once idle and ready.
  useEffect(() => {
    if (skipDrain.current) { skipDrain.current = false; return; }
    if (!busy && phase === 'ready' && queue.length) {
      const [next, ...rest] = queue;
      setQueue(rest);
      void run(next.text, next.images);
    }
  }, [busy, phase, queue, run]);
  // The model has answered and only subagents are still running: send the queue now, do not wait for them.
  const replyReady = useMemo(() => {
    let lastUser = -1;
    entries.forEach((e, i) => { if (e.kind === 'user') lastUser = i; });
    const tail = entries.slice(lastUser + 1);
    if (!tail.some((e) => e.kind === 'assistant' && e.text)) return false;
    if (tail.some((e) => e.kind === 'tool' && e.status === 'in_progress' && !isSubagentTool(e))) return false;
    return runningSubagents(tail).length > 0;
  }, [entries]);
  const flushed = useRef(false);
  useEffect(() => {
    if (!queue.length) { flushed.current = false; return; }
    if (!busy || !replyReady || flushed.current) return;
    flushed.current = true;
    const op = sendNow(queue, 0);
    if (!op) return;
    skipDrain.current = true;
    setQueue(op.items); setQIndex(-1);
    scrollChat((s) => toBottom(s));
    void harness.current?.cancel().finally(() => { void run(op.item.text, op.item.images, { force: true }); });
  }, [busy, replyReady, queue, run, scrollChat]);

  // eslint-disable-next-line react-hooks/exhaustive-deps
  useEffect(() => { for (const w of projectWarningsOf(initialCfg)) notice(w, 'warn'); }, []);
  useEffect(() => { if (initialPrompt) setQueue([{ text: initialPrompt, images: initialImages ?? [] }]); }, [initialPrompt, initialImages]);
  useEffect(() => {
    const file = join(paths.home, 'stream.jsonl');
    let at = 0;
    let hold = '';
    const take = () => {
      let buf: Buffer;
      try { buf = readFileSync(file); } catch { return; }
      if (buf.length < at) { at = 0; hold = ''; }
      if (buf.length === at) return;
      hold += buf.subarray(at).toString('utf8');
      at = buf.length;
      const lines = hold.split('\n');
      hold = lines.pop() ?? '';
      for (const line of lines) {
        if (!line) continue;
        try {
          const row = JSON.parse(line) as { k?: string; t?: string };
          const kind = row.k === 'assistant' || row.k === 'thought' ? row.k : '';
          if (!kind || !row.t) continue;
          const text = row.t;
          setEntries((es) => appendTextChunk(es, kind, text));
        } catch { /* a torn line is kept in hold */ }
      }
    };
    let watcher: ReturnType<typeof watch> | undefined;
    try { watcher = watch(file, take); } catch { /* created on the next backend start */ }
    const t = setInterval(take, 150);
    return () => { clearInterval(t); try { watcher?.close(); } catch { /* already closed */ } };
  }, []);

  const addImage = useCallback((raw: string) => {
    try { const a = loadImage(raw, cwd); setPending((p) => [...p, a]); notice(`attached ${describeAttachment(a)}${imageRoute(cfg) ? ` · ${imageRoute(cfg)}` : ''}`); }
    catch (e) { notice(errorText(e), 'warn'); }
  }, [cwd, cfg, notice]);
  const addClipboard = useCallback(() => {
    try {
      const a = clipboardImage();
      if (!a) { notice('the clipboard holds no image', 'warn'); return; }
      setPending((p) => [...p, a]); notice(`attached ${describeAttachment(a)} from the clipboard`);
    } catch (e) { notice(errorText(e), 'warn'); }
  }, [notice]);

  const applyMode = useCallback(async (id: string, leftPlan = false) => {
    const h = harness.current;
    const m = getMode(id);
    const next = { ...cfg, mode: m.id };
    setCfg(next);
    persist(next);
    if (!h) return;
    try {
      // With the backend bridge the switch is in place (even mid-turn); otherwise the backend restarts.
      const inPlace = !!h.bridge?.ready;
      if (!inPlace) setPhase('starting');
      h.cfg = { ...h.cfg, mode: m.id };
      await h.setMode(m);
      if (!inPlace) setPhase('ready');
      notice(leftPlan ? `plan mode exited (confirmed) → ${m.label}: ${m.blurb}` : `mode → ${m.label}: ${m.blurb}`);
    } catch (err) { setPhase('error'); notice(errorText(err), 'error'); }
  }, [cfg, persist, notice]);

  /**
   * Every user mode change goes through here. Two moves need an explicit yes in a box that opens on
   * "No" and ignores keys typed before it appeared (armAt): leaving plan mode, and entering
   * always-approve from any mode (Shift+Tab, Ctrl+O, /always-approve, /yolo, /mode, the mode picker).
   * `skipTo`: when the cycle lands on always-approve, a third choice moves on to the next mode instead.
   */
  const switchMode = useCallback(async (id: string, skipTo?: string) => {
    const m = getMode(id);
    if (m.id === cfg.mode) return applyMode(m.id);
    const fromPlan = cfg.mode === 'plan' && m.id !== 'plan';
    const danger = m.id === 'always-approve';
    if (!fromPlan && !danger) return applyMode(m.id);
    const cur = getMode(cfg.mode);
    const stay = fromPlan ? 'still in plan mode' : `still in ${cur.label}`;
    const skip = danger && skipTo && skipTo !== cfg.mode ? getMode(skipTo) : undefined;
    setModal({
      type: 'picker', index: 0, armAt: armAt(),
      title: danger ? `Switch to ALWAYS-APPROVE? Commands run unsandboxed and nothing asks first.` : `Leave plan mode for ${m.label}? (${m.blurb})`,
      items: [
        { label: `No, stay in ${cur.label}`, value: 'no', hint: fromPlan ? 'read-only; keep planning' : cur.blurb, color: MODE_COLOR[cur.id] },
        ...(skip ? [{ label: `Skip to ${skip.label}`, value: 'skip', hint: skip.blurb, color: MODE_COLOR[skip.id] }] : []),
        { label: `Yes, switch to ${m.label}`, value: 'yes', hint: danger ? 'full access: commands run unsandboxed without asking' : 'the agent can act on the plan', color: MODE_COLOR[m.id] },
      ],
      onPick: (v) => {
        setModal(null);
        if (v === 'yes') void applyMode(m.id, fromPlan);
        else if (v === 'skip' && skip) void switchMode(skip.id);
        else notice(stay);
      },
      onCancel: () => { setModal(null); notice(stay); },
    });
  }, [cfg, applyMode, notice]);

  const switchModel = useCallback(async (provider: ProviderId, model: string, session = false) => {
    const h = harness.current;
    const prev = { ...cfg };
    const next = { ...cfg, provider, model };
    pinsRef.current.model = session;
    setCfg(next);
    persist(next);
    // Before the first prompt there is no backend yet: the next start uses the new model. Say so all the same.
    if (!h) { notice(`model → ${wireModel(provider, model, next.modelVariant)}${provider !== 'openrouter' ? ` (${providerLabel(provider)})` : ''}${savedNote(session)}`); return; }
    const was = { provider: h.cfg.provider, model: h.cfg.model };
    try {
      if (provider === h.cfg.provider && phase === 'ready') {
        setPhase('starting');
        await h.setModel(provider, model);
        setPhase('ready');
      } else {
        setPhase('starting');
        h.cfg = { ...h.cfg, provider, model };
        await h.restart(undefined, { revert: () => { h.cfg = { ...h.cfg, ...was }; } });
        setPhase('ready');
      }
      notice(`model → ${wireModel(provider, model, h.cfg.modelVariant)}${provider !== 'openrouter' ? ` (${providerLabel(provider)})` : ''}${savedNote(session)}`);
    } catch (err) {
      // Never leave the status bar on a model the session is not using: revert and say so.
      setCfg(prev);
      persist(prev);
      setPhase(harness.current?.conn ? 'ready' : 'error');
      notice(`could not switch to ${model}: ${errorText(err)}; still on ${was.model}`, 'error');
    }
  }, [cfg, persist, notice, phase, savedNote]);

  const restartWithKeys = useCallback(async () => {
    const h = harness.current;
    if (!h) return;
    setPhase('starting');
    try { h.cfg = { ...cfg }; await h.restart(); setPhase('ready'); notice('settings saved; backend restarted with the new credentials'); }
    catch (err) { setPhase('error'); notice(errorText(err), 'error'); }
  }, [cfg, notice]);
  restartWithKeysRef.current = restartWithKeys;

  const openModelPicker = useCallback((provider: ProviderId = cfg.provider, session = false) => {
    const items: PickItem[] = modelsFor(provider, cfg).map((m) => ({ label: m.id, value: m.id, hint: [m.contextWindow ? `${Math.round(m.contextWindow / 1000)}k ctx` : '', isVisionModel(provider, m.id, cfg) ? 'vision' : '', reasoningLabel(provider, m.id, cfg), m.paid ? 'paid' : ''].filter(Boolean).join(' · ') || undefined }));
    // Models from the other configured providers too (BYO endpoints and OpenRouter), labelled; picking one switches provider explicitly.
    const others = (['openrouter', ...Object.keys(cfg.providers)] as ProviderId[]).filter((p, i, a) => p !== provider && a.indexOf(p) === i);
    for (const p of others) for (const m of modelsFor(p, cfg)) items.push({ label: m.id, value: `__via\u0000${p}\u0000${m.id}`, hint: [`via ${providerLabel(p)}`, isVisionModel(p, m.id, cfg) ? 'vision' : '', reasoningLabel(p, m.id, cfg)].filter(Boolean).join(' · ') });
    items.push({ label: 'Other model id…', value: '__other', hint: 'type any id' });
    if (provider === 'openrouter') items.push({ label: 'Browse live list…', value: '__live', hint: 'free + deepseek/* from openrouter.ai' });
    // Every bring-your-own endpoint gets its own live list, the current one first.
    for (const p of [provider, ...others].filter((p) => p !== 'openrouter' && cfg.providers[p]))
      items.push({ label: p === provider ? 'Browse live list…' : `Browse ${providerLabel(p)} live list…`, value: `__byolive\u0000${p}`, hint: `GET ${cfg.providers[p].baseURL}/models` });
    if (provider !== 'openrouter' && others.includes('openrouter' as ProviderId)) items.push({ label: 'Browse OpenRouter live list…', value: '__live', hint: 'free + deepseek/* from openrouter.ai' });
    setModal({ type: 'picker', title: `Model · ${providerLabel(provider)}${session ? ' · this session only' : ' · saved as default (/model --session for this session only)'}`, items, index: Math.max(0, items.findIndex((i) => i.value === cfg.model)), onPick: (v) => {
      pinsRef.current.model = session;
      if (v === '__other') {
        setModal({ type: 'input', title: `Model id · ${providerLabel(provider)}`, hint: 'e.g. vendor/model-name:free', value: '', secret: false, onSubmit: (id) => {
          setModal(null);
          if (!id) return;
          const c2 = { ...cfg };
          if (provider === 'openrouter' && !c2.openrouterModels.includes(id)) c2.openrouterModels = [...c2.openrouterModels, id];
          const pc = c2.providers[provider];
          if (pc && !pc.models.includes(id)) c2.providers = { ...c2.providers, [provider]: { ...pc, models: [...pc.models, id] } };
          persist({ ...c2, provider, model: id });
          if (harness.current) harness.current.cfg = { ...harness.current.cfg, openrouterModels: c2.openrouterModels, providers: c2.providers, provider, model: id };
          setCfg({ ...c2, provider, model: id });
          // New ids must be registered in the patch, so restart.
          void (async () => { const h = harness.current; if (!h) return; setPhase('starting'); try { await h.restart(); setPhase('ready'); notice(`model → ${id}${savedNote(session)}`); } catch (e) { restartFailed(h, 'restart', e); } })();
        } });
        return;
      }
      if (v.startsWith('__via\u0000')) { const [, p, id] = v.split('\u0000'); setModal(null); void switchModel(p as ProviderId, id, session); return; }
      if (v.startsWith('__byolive\u0000')) {
        const bp = v.split('\u0000')[1] as ProviderId;
        const pc = cfg.providers[bp];
        setModal({ type: 'text', title: 'Loading models…', lines: [[{ t: `fetching ${pc.baseURL}/models`, c: C.comment }]], offset: 0 });
        listEndpointModelInfo(pc.baseURL, resolveKey(bp, cfg).value).then((list) => {
          const its = list.slice(0, 200).map((m) => ({ label: m.id, value: m.id, hint: [pc.models.includes(m.id) ? 'saved' : 'new', m.vision || isVisionModel(bp, m.id, cfg) ? 'vision' : '', reasoningLabel(bp, m.id, cfg, m.reasoning)].filter(Boolean).join(' · ') }));
          setModal({ type: 'picker', title: `Models at ${providerLabel(bp)} (live)`, items: its, index: 0, onPick: (id) => {
            setModal(null);
            const info = list.find((m) => m.id === id);
            // Register a new id; an endpoint that says the model reasons gets it marked so the effort is sent.
            const addReason = info?.reasoning && !pc.reasoning?.includes(id);
            const c2 = pc.models.includes(id) && !addReason ? cfg : { ...cfg, providers: { ...cfg.providers, [bp]: { ...pc, models: pc.models.includes(id) ? pc.models : [...pc.models, id], ...(addReason ? { reasoning: [...(pc.reasoning ?? []), id] } : {}) } } };
            if (c2 !== cfg) { setCfg(c2); persist(c2); if (harness.current) harness.current.cfg = { ...harness.current.cfg, providers: c2.providers }; }
            const h = harness.current;
            if (c2 === cfg || !h) return void switchModel(bp, id, session);
            // New ids must be registered in the patch, so restart.
            const c3 = { ...c2, provider: bp, model: id }; setCfg(c3); persist(c3); h.cfg = { ...h.cfg, provider: bp, model: id };
            setPhase('starting'); h.restart().then(() => { setPhase('ready'); notice(`model → ${id} (${providerLabel(bp)})${addReason ? ' · marked as a reasoning model (the endpoint lists reasoning)' : ''}${savedNote(session)}`); }, (e) => restartFailed(h, 'restart', e));
          } });
        }, (e) => setModal({ type: 'text', title: 'Error', lines: [[{ t: `could not list models: ${errorText(e)}`, c: C.red }]], offset: 0 }));
        return;
      }
      if (v === '__live') {
        setModal({ type: 'text', title: 'Loading free models…', lines: [[{ t: 'fetching https://openrouter.ai/api/v1/models', c: C.comment }]], offset: 0 });
        fetchOpenRouterModels().then((all) => {
          const list = all.filter((m) => m.tools && (m.free || m.id.startsWith('deepseek/')));
          const its = list.map((m) => ({ label: m.id, value: m.id, hint: [`${Math.round(m.context / 1000)}k ctx`, m.vision ? 'vision' : '', m.free ? 'free' : 'paid'].filter(Boolean).join(' · ') }));
          setModal({ type: 'picker', title: 'Tool-capable models on OpenRouter (live): free, plus DeepSeek', items: its, index: 0, onPick: (id) => {
            setModal(null);
            const c2 = { ...cfg, provider: 'openrouter' as ProviderId, model: id, openrouterModels: cfg.openrouterModels.includes(id) || modelsFor('openrouter', cfg).some((m) => m.id === id) ? cfg.openrouterModels : [...cfg.openrouterModels, id] };
            persist(c2); setCfg(c2);
            const h = harness.current; if (!h) return;
            h.cfg = { ...h.cfg, ...c2 };
            setPhase('starting');
            h.restart().then(() => { setPhase('ready'); notice(`model → ${id}${savedNote(session)}`); }, (e) => restartFailed(h, 'restart', e));
          } });
        }, (e) => setModal({ type: 'text', title: 'Error', lines: [[{ t: errorText(e), c: C.red }]], offset: 0 }));
        return;
      }
      setModal(null);
      void switchModel(provider, v, session);
    } });
  }, [cfg, persist, switchModel, notice, savedNote]);

  const addProviderFlow = useCallback(() => {
    const choices: PickItem[] = [
      ...PRESETS.filter((p) => !p.viaOpenRouter).map((p) => ({ label: p.label, value: p.id, hint: p.noKey ? `local · ${p.baseURL}` : p.baseURL })),
      { label: 'Anthropic (Claude)', value: 'anthropic', hint: 'runs through your OpenRouter key' },
      { label: 'Other OpenAI-compatible URL…', value: '__url', hint: 'any /v1 endpoint' },
    ];
    const finish = (name: string, baseURL: string, presetId: string | undefined, noKey: boolean, key: string | undefined) => {
      if (key) saveKey(name, key);
      setModal({ type: 'text', title: `Adding ${name}…`, lines: [[{ t: `listing models at ${baseURL}`, c: C.comment }]], offset: 0 });
      void listEndpointModels(baseURL, key).then((ids) => ids, (e) => { notice(`could not list models at ${baseURL}: ${errorText(e)}; add ids with /model → Other`, 'warn'); return [] as string[]; }).then((ids) => {
        const c2: BsConfig = { ...cfg, providers: { ...cfg.providers, [name]: { baseURL, models: ids.slice(0, 200), ...(presetId ? { preset: presetId } : {}), ...(noKey ? { noKey } : {}) } } };
        setCfg(c2); persist(c2);
        if (harness.current) harness.current.cfg = { ...harness.current.cfg, providers: c2.providers };
        notice(`added ${name} (${ids.length} models)`);
        if (ids.length) openModelPicker(name); else setModal(null);
      });
    };
    const askKey = (name: string, baseURL: string, presetId?: string) => {
      const pr = preset(presetId);
      if (pr?.noKey) return finish(name, baseURL, presetId, true, undefined);
      const existing = resolveKey(name, { ...cfg, providers: { ...cfg.providers, [name]: { baseURL, models: [], preset: presetId } } });
      if (existing.value) { notice(`using ${name} key from ${existing.source === 'env' ? `env ${existing.envName}` : 'keys file'}`); return finish(name, baseURL, presetId, false, undefined); }
      setModal({ type: 'input', title: `${pr?.label ?? name} API key`, hint: `sent only to ${new URL(baseURL).host} · saved 0600 · empty Enter if none`, value: '', secret: true, onSubmit: (k) => finish(name, baseURL, presetId, false, k || undefined) });
    };
    setModal({ type: 'picker', title: 'Add a provider (optional; your OpenRouter key already covers DeepSeek, Claude and more)', items: choices, index: 0, onPick: (v) => {
      if (v === 'anthropic') {
        const ids = ['anthropic/claude-sonnet-4.5', 'anthropic/claude-haiku-4.5'];
        const c2 = { ...cfg, openrouterModels: [...new Set([...cfg.openrouterModels, ...ids])] };
        setCfg(c2); persist(c2); if (harness.current) harness.current.cfg = { ...harness.current.cfg, openrouterModels: c2.openrouterModels };
        notice('Claude models added to the OpenRouter list (paid); pick one with /model'); setModal(null); return;
      }
      if (v === '__url') {
        setModal({ type: 'input', title: 'Provider name', hint: 'lowercase, e.g. myllm', value: '', secret: false, onSubmit: (name) => {
          if (!validProviderName(name)) { notice('bad name: lowercase letters, digits, dashes; not "openrouter"', 'warn'); setModal(null); return; }
          setModal({ type: 'input', title: `${name}: OpenAI-compatible base URL`, hint: 'e.g. https://api.example.com/v1 or http://localhost:8000/v1', value: '', secret: false, onSubmit: (url) => {
            try { const u = new URL(url); if (!/^https?:$/.test(u.protocol)) throw new Error('http(s) only'); } catch { notice(`bad URL ${url}`, 'warn'); setModal(null); return; }
            askKey(name, url.replace(/\/+$/, ''));
          } });
        } });
        return;
      }
      const pr = preset(v)!;
      askKey(pr.id, pr.baseURL!, pr.id);
    } });
  }, [cfg, persist, notice, openModelPicker]);

  const openSettings = useCallback(() => {
    const keyItem = (p: ProviderId): PickItem => {
      const k = resolveKey(p, cfg);
      return { label: `${providerLabel(p)} API key`, value: `key:${p}`, hint: k.source === 'env' ? `${maskKey(k.value)} (env ${k.envName})` : k.source === 'file' ? `${maskKey(k.value)} (saved)` : k.source === 'not-needed' ? 'not needed (local)' : `not set (env ${keyEnvFor(p, cfg)[0]})` };
    };
    const items: PickItem[] = [
      keyItem('openrouter'), ...Object.keys(cfg.providers).map(keyItem),
      { label: 'Add a provider…', value: 'add', hint: 'OpenAI · Groq · Together · DeepSeek direct · Ollama · LM Studio · any URL' },
      { label: 'Provider', value: 'provider', hint: providerLabel(cfg.provider) },
      { label: 'Model', value: 'model', hint: cfg.model },
      { label: 'Vision model', value: 'vision', hint: cfg.visionModel ? `${cfg.visionModel} (offered first when the model has no image input)` : 'none' },
      { label: 'Fallback models', value: 'fallback', hint: describeFallback(cfg) },
      { label: 'OpenRouter variant', value: 'variant', hint: cfg.modelVariant ? `:${cfg.modelVariant}` : 'off' },
      { label: 'Subagents', value: 'subagents', hint: describePlanSafe(cfg).length > 1 ? `${describePlanSafe(cfg).length} tools (options)` : describePlanSafe(cfg)[0] },
      { label: 'Permission mode', value: 'mode', hint: `${mode.id} (${presetFor(mode, cfg.sandbox)})` },
      { label: 'Reasoning effort', value: 'effort', hint: effortLabel(cfg.effort) },
      { label: 'Sandbox', value: 'sandbox', hint: cfg.sandbox || 'follows the mode' },
      { label: 'Tool network', value: 'net', hint: cfg.toolNetwork ? 'ALLOWED for shell commands (Enter blocks it)' : 'blocked for shell commands (Enter allows it this session)' },
      { label: 'Close', value: 'close', hint: `config: ${tildify(paths.config)}` },
    ];
    setModal({ type: 'picker', title: `Settings · keys are stored in ${tildify(paths.keys)} (0600) or read from env`, items, index: 0, onPick: (v) => {
      if (v.startsWith('key:')) {
        const p = v.slice(4) as ProviderId;
        setModal({ type: 'input', title: `${providerLabel(p)} API key`, hint: 'paste key and press Enter · empty Enter removes the saved key · Esc cancels', value: '', secret: true, onSubmit: (val) => {
          const save = () => { saveKey(p, val || undefined); setModal(null); notice(val ? `${providerLabel(p)} key saved to ${tildify(paths.keys)} (0600)` : `${providerLabel(p)} key removed`); void restartWithKeys(); };
          if (p !== 'openrouter' || !val) return save();
          setModal((m) => (m && m.type === 'input' ? { ...m, busy: true, hint: 'checking with openrouter.ai…' } : m));
          void validateOpenRouterKey(val).then((chk) => {
            if (!chk.ok && chk.status !== undefined) { setModal((m) => (m && m.type === 'input' ? { ...m, busy: false, value: '', error: `${chk.error}; not saved`, hint: 'paste again · Esc cancels' } : m)); return; }
            save();
          });
        } });
      } else if (v === 'add') addProviderFlow();
      else if (v === 'vision') {
        setModal({ type: 'input', title: 'Vision model offered for image turns (OpenRouter id, or provider:id); empty = none', hint: 'e.g. nvidia/nemotron-3.5-super-vl:free · used only after you pick it in the image prompt (TUI) or for headless runs, with a notice', value: cfg.visionModel ?? '', secret: false, onSubmit: (val) => {
          setModal(null);
          changeSetting('vision_model', val.trim() || 'none', false, false);
        } });
      }
      else if (v === 'fallback') runCommandRef.current('/fallback');
      else if (v === 'variant') runCommandRef.current('/variant');
      else if (v === 'subagents') runCommandRef.current('/subagents');
      else if (v === 'provider') openProviderPicker();
      else if (v === 'model') openModelPicker();
      else if (v === 'mode') openModePicker();
      else if (v === 'effort') openEffortPicker();
      else if (v === 'net') {
        setModal(null);
        const allow = !cfg.toolNetwork;
        const c2 = { ...cfg, toolNetwork: allow }; setCfg(c2);
        void harness.current?.setToolNetwork(allow).then(() => notice(allow ? 'tool network ALLOWED for shell commands in this session' : 'tool network blocked for shell commands'), (e) => notice(errorText(e), 'warn'));
      } else if (v === 'sandbox') {
        const items = [{ label: 'follows the mode', value: '' }, ...Object.entries(SANDBOX_PROFILES).map(([k, p]) => ({ label: k, value: k, hint: p.label }))];
        setModal({ type: 'picker', title: 'Sandbox profile (applies now; restarts the backend)', items, index: Math.max(0, items.findIndex((i) => i.value === (cfg.sandbox ?? ''))), onPick: (sb) => {
          setModal(null);
          const c2 = { ...cfg, sandbox: sb }; setCfg(c2);
          const saved = loadConfig(); saveConfig({ ...saved, sandbox: sb });
          const h = harness.current; if (!h) return;
          h.cfg = { ...h.cfg, sandbox: sb }; setPhase('starting');
          h.restart().then(() => { setPhase('ready'); notice(`sandbox → ${sb || 'follows the mode'}`); }, (e) => restartFailed(h, 'restart', e));
        } });
      }
      else setModal(null);
    } });
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [cfg, mode, notice, persist, restartWithKeys, openModelPicker, addProviderFlow, changeSetting]);
  // Ink's useInput drops function keys (F2 arrives as an empty input), so watch the raw stdin chunks for F2.
  const { internal_eventEmitter: rawInput } = useStdin() as unknown as { internal_eventEmitter?: NodeJS.EventEmitter };
  const f2Ref = useRef<() => void>(() => {});
  f2Ref.current = () => { if (!modal) openSettings(); };
  // Home/End (Ink reports them as empty input too): with an empty prompt, or with Ctrl/Shift, they jump the
  // chat to the first / latest message; in a non-empty prompt they move the cursor to its start / end.
  const homeEndRef = useRef<(which: 'home' | 'end', mod: boolean) => void>(() => {});
  homeEndRef.current = (which, mod) => {
    if (modal) return;
    if (input && !mod) { setCursor(which === 'home' ? 0 : input.length); return; }
    scrollChat((s, h) => (which === 'home' ? toTop(s, h) : toBottom(s)));
  };
  // The mouse wheel scrolls the chat (or the open text viewer), never the terminal.
  const wheelRef = useRef<(dir: number) => void>(() => {});
  wheelRef.current = (dir) => {
    if (modal?.type === 'text') {
      const m = modal;
      setModal({ ...m, offset: Math.max(0, Math.min(Math.max(0, m.lines.length - 5), m.offset + dir * WHEEL_ROWS)) });
      return;
    }
    if (modal) return;
    scrollChat((s, h) => scrollBy(s, -dir * WHEEL_ROWS, h));
  };
  useEffect(() => {
    if (!rawInput) return;
    const onRaw = (chunk: string | Buffer) => {
      if (currentPaste() !== null) return;
      const d = chunk.toString();
      if (d === '\x1bOQ' || d === '\x1b[12~') f2Ref.current();
      const he = homeEndKey(d);
      if (he) homeEndRef.current(he.which, he.mod);
    };
    rawInput.on('input', onRaw);
    return () => { rawInput.off('input', onRaw); };
  }, [rawInput]);

  const openProviderPicker = useCallback(() => {
    const items: PickItem[] = ['openrouter', ...Object.keys(cfg.providers)].map((p) => {
      const k = resolveKey(p, cfg);
      const where = p === 'openrouter' ? 'openrouter.ai' : cfg.providers[p]?.native ? 'harness route' : (cfg.providers[p]?.baseURL || 'no endpoint');
      return { label: providerLabel(p), value: p, hint: `${where} · ${k.source === 'none' ? 'no key' : k.source === 'not-needed' ? 'local' : 'key ready'}` };
    });
    items.push({ label: 'Add a provider…', value: '__add', hint: 'OpenAI · Groq · Together · Ollama · LM Studio · any URL' });
    setModal({ type: 'picker', title: 'Provider', items, index: Math.max(0, items.findIndex((i) => i.value === cfg.provider)), onPick: (v) => {
      if (v === '__add') return addProviderFlow();
      const p = v as ProviderId;
      const model = p === cfg.provider ? cfg.model : defaultModelFor(p, cfg);
      if (!model) { openModelPicker(p); return; }
      setModal(null);
      void switchModel(p, model);
    } });
  }, [cfg, switchModel, openModelPicker, addProviderFlow]);

  const openModePicker = useCallback(() => {
    const items = MODES.map((m) => ({ label: m.label, value: m.id, hint: m.blurb, color: MODE_COLOR[m.id] }));
    setModal({ type: 'picker', title: 'Mode  (Shift+Tab cycles)', items, index: MODES.findIndex((m) => m.id === cfg.mode), onPick: (v) => { setModal(null); if (v !== cfg.mode) void switchMode(v); } });
  }, [cfg, switchMode]);

  const openEffortPicker = useCallback((session = false) => {
    const h = harness.current;
    // B29: only the levels this model takes; a model without reasoning gets no picker at all.
    const choices = ['', ...reasoningFor(cfg.provider, cfg.model, cfg).levels];
    if (choices.length < 2) {
      const mark = cfg.provider !== 'openrouter' ? ` (if it does reason: \`${COMMAND} providers reasoning ${cfg.provider} ${cfg.model}\`)` : '';
      notice(`${cfg.model} takes no reasoning effort: ${h ? h.reasoningNote() : 'not started'}${mark}`);
      return;
    }
    const items = choices.map((e) => ({ label: effortLabel(e), value: e, ...(e === '' && h ? { hint: h.defaultEffortHint() } : {}) }));
    setModal({ type: 'picker', title: `Reasoning effort · ${cfg.model}${session ? ' · this session only' : ' · saved as default (/effort --session for this session only)'}`, items, index: Math.max(0, choices.indexOf(cfg.effort)), onPick: async (v) => {
      setModal(null);
      try { await h?.setEffort(v); const c2 = { ...cfg, effort: v }; pinsRef.current.effort = session; setCfg(c2); persist(c2); notice(`effort → ${effortLabel(v)}${savedNote(session)}`); }
      catch (err) { notice(errorText(err), 'warn'); }
    } });
  }, [cfg, persist, notice, savedNote]);

  const showText = useCallback((title: string, lines: Line[]) => setModal({ type: 'text', title, lines, offset: 0 }), []);
  /** The release notes: the CHANGELOG.md that ships with the package, in the text viewer. */
  const showChangelog = () => {
    let text: string;
    try { text = readFileSync(join(PACKAGE_ROOT, 'CHANGELOG.md'), 'utf8'); } catch { notice('CHANGELOG.md is not in this install', 'warn'); return; }
    showText('Changelog · Esc closes', text.trimEnd().split('\n').map((t) => [{ t, c: t.startsWith('## ') ? C.fg : C.fgDark, b: t.startsWith('## ') }]));
  };

  const sessionInfo = useCallback(() => {
    const id = harness.current?.sessionId;
    return id ? findSession(id) : undefined;
  }, []);

  const resumeSession = useCallback(async (id: string) => {
    const s = resumeCandidates(cwd).find((x) => x.id === id) ?? findSession(id);
    const h = harness.current;
    // Show the saved chat right away, from its log; the backend boots behind it (it used to show the home screen
    // and the start animation until it was up). The log watcher later adds only what is not on screen yet.
    let shown: Entry[] = [];
    const file = s?.file ?? sessionFile(id);
    if (file) { try { const { messages, settles } = readSyncLog(file); shown = applySettles(entriesFrom(messages), settles); } catch { /* a torn log: the watcher fills it in */ } }
    setEntries(shown); setUsage(null); usageRef.current = null; setExpanded(new Set());
    scrollChat((st) => toBottom(st));
    if (h) await h.stop().catch(() => undefined);
    // A session resumes in the folder it started in; its project's settings come along — always, so
    // returning to a session in this folder restores this folder's values too.
    const target = s?.cwd || cwd;
    const eff = withProject(loadConfig(), target);
    const rcfg = { ...cfgRef.current };
    for (const f of PROJECT_FIELDS) { if (sessionFieldsRef.current.has(f)) continue; if ((eff as any)[f] === undefined) delete (rcfg as any)[f]; else (rcfg as any)[f] = (eff as any)[f]; }
    setCfg(rcfg); cfgRef.current = rcfg;
    await boot(rcfg, id, target);
    notice(`resumed ${s?.title || id}${s?.cwd ? ` · ${tildify(s.cwd)}` : ''}`);
  }, [boot, cfg, cwd, notice, scrollChat]);

  // `--resume <id>` opens that session at startup. Without this the backend starts a new session on the first prompt.
  const resumedAtStart = useRef(false);
  useEffect(() => {
    if (!resume || resumedAtStart.current) return;
    resumedAtStart.current = true;
    void resumeSession(resume);
  }, [resume, resumeSession]);

  const toggleMode = useCallback((id: string) => { void switchMode(cfg.mode === id ? 'ask' : id); }, [cfg, switchMode]);

  const command = useCallback((line: string) => {
    const [raw, ...rest] = line.trim().split(/\s+/);
    const arg = rest.join(' ');
    const cmd = COMMAND_ALIASES[raw] ?? raw;
    const h = harness.current;
    switch (cmd) {
      case '/help': return showText('Help', helpLines());
      case '/changelog': return showChangelog();
      case '/mode': return arg ? void switchMode(arg) : openModePicker();
      case '/plan': {
        if (noPlan) { notice('plan mode is disabled (--no-plan or plan_mode = false)', 'warn'); return; }
        if (cfg.mode !== 'plan') void switchMode('plan');
        else if (!arg) notice('already in plan mode (read-only) · Shift+Tab or /ask to leave');
        if (arg) setQueue((q) => [...q, { text: arg, images: [] }]);
        return;
      }
      case '/ask': return cfg.mode === 'ask' ? notice('already in ask mode') : void switchMode('ask');
      case '/dont-ask': return cfg.mode === 'dont-ask' ? notice('already in dont-ask mode · /ask to leave') : void switchMode('dont-ask');
      case '/auto': return toggleMode('auto');
      case '/always-approve': return toggleMode('always-approve');
      // B25: provider:model switches the provider too (same parsing as /subagents and -m).
      case '/model': {
        const [a, session] = sessionArg(arg);
        if (!a) return openModelPicker(cfg.provider, session);
        const hits = searchModels(a, cfg);
        if (hits.length) return void switchModel(hits[0].provider, hits[0].id, session);
        const t = parseTarget(a, cfg);
        return void switchModel(t.provider, t.model, session);
      }
      case '/provider': return openProviderPicker();
      case '/image': {
        if (!arg || arg === 'paste' || arg === 'clipboard') return addClipboard();
        if (arg === 'clear') { setPending([]); notice('attachments cleared'); return; }
        return addImage(arg);
      }
      case '/update': {
        notice('checking for updates…');
        void checkStatus(cfg).then((st) => {
          if (st.error) notice(`update check failed: ${st.error}`, 'warn');
          else if (st.update_available) notice(`${NAME} ${st.latest_version} is available (you have ${st.current_version}) · quit and run \`${COMMAND} update\``);
          else notice(`${NAME} ${st.current_version} is up to date (latest ${st.channel}: ${st.latest_version ?? 'none'})`);
        });
        return;
      }
      case '/effort': { const [a, session] = sessionArg(arg); if (a) { void (h ? h.setEffort(a === 'default' ? '' : a) : Promise.resolve()).then(() => { const c2 = { ...cfg, effort: a === 'default' ? '' : a }; pinsRef.current.effort = session; setCfg(c2); persist(c2); notice(`reasoning effort → ${a}${savedNote(session)}`); }, (e) => notice(errorText(e), 'warn')); return; } return openEffortPicker(session); }
      case '/variant': {
        const [a, project] = projectArg(arg);
        if (a) return changeSetting('model_variant', a, project, true);
        const items = [{ label: 'off', value: 'off', hint: 'OpenRouter default routing' }, ...ROUTING_VARIANTS.map((v) => ({ label: `:${v}`, value: v, hint: v === 'nitro' ? 'highest throughput providers' : v === 'floor' ? 'lowest price providers' : 'providers with the best tool-calling quality' }))];
        // Only note a skip for the variant actually set; the per-pick note comes from changeSetting.
        const skip = cfg.modelVariant ? variantSkipped(cfg.provider, cfg.model, cfg.modelVariant) : undefined;
        setModal({ type: 'picker', title: `OpenRouter variant for non-:free models (now ${cfg.modelVariant || 'off'}) · add --project for this project only`, body: skip ? `now: ${skip}` : undefined, items, index: Math.max(0, items.findIndex((i) => i.value === (cfg.modelVariant || 'off'))), onPick: (v) => { setModal(null); changeSetting('model_variant', v, project, true); } });
        return;
      }
      case '/fallback': {
        const [a, project] = projectArg(arg);
        if (a === 'default') return unsetSetting('fallback_models', project);
        if (a) return changeSetting('fallback_models', a, project, false);
        setModal({ type: 'input', title: `Fallback models, in order (now: ${describeFallback(cfg)})`, hint: 'comma list (model or provider:model) · none = never fall back · default = free chain on :free models only · add --project for this project', value: cfg.fallbackModels?.join(', ') ?? '', secret: false, onSubmit: (val) => {
          setModal(null);
          const [v, pj] = projectArg(val.trim());
          if (!v || v === 'default') unsetSetting('fallback_models', project || pj);
          else changeSetting('fallback_models', v, project || pj, false);
        } });
        return;
      }
      case '/subagents': case '/subagent-effort': {
        const isModel = cmd === '/subagents';
        const key = isModel ? 'subagent_model' : 'subagent_effort';
        const optKey = isModel ? 'subagent_model_options' : 'subagent_effort_options';
        const [a0, project] = projectArg(arg);
        const [a, session] = sessionArg(a0);
        if (project && session) { notice('use either --project or --session', 'warn'); return; }
        const m = /^options\s+(.+)$/i.exec(a);
        if (m) { changeSetting(optKey, m[1], project, false, session); return changeSetting(key, 'options', project, true, session); }
        if (a) return changeSetting(key, a, project, true, session);
        let lines: Line[];
        try { lines = describePlan(subagentPlan(cfg)).map((l) => [{ t: l, c: C.fg }]); } catch (e) { lines = [[{ t: errorText(e), c: C.red }]]; }
        return showText(isModel ? 'Subagent models' : 'Subagent reasoning effort', [
          ...lines, [],
          [{ t: isModel ? '/subagents inherit' : '/subagent-effort inherit', c: C.teal }, { t: '  pinned to yours (default)', c: C.comment }],
          [{ t: isModel ? '/subagents <model | provider:model>' : '/subagent-effort <off..max>', c: C.teal }, { t: '  one fixed choice', c: C.comment }],
          [{ t: isModel ? '/subagents options cheap=x/y|grep and summaries; vision=a/b|screenshots' : '/subagent-effort options quick=low|lookups; deep=high|design work', c: C.teal }, { t: '  options with notes; the agent picks by note', c: C.comment }],
          [{ t: 'saved as default in the global config (later runs, headless too) · --session: this session only · --project: this project\'s .bs/config.json', c: C.comment }],
        ]);
      }
      case '/max-agents': {
        const [a0, project] = projectArg(arg);
        const [a, session] = sessionArg(a0);
        if (project && session) { notice('use either --project or --session', 'warn'); return; }
        if (a) return changeSetting('max_agents', /^(off|default|none)$/i.test(a) ? '0' : a, project, true, session);
        return showText('Max agents', [
          [{ t: `max_agents: ${cfg.maxAgents || 'off'}`, c: C.fg }, { t: '   most agents running at once, the main one included', c: C.comment }],
          [{ t: `max_subagents: ${cfg.maxSubagents || 40}`, c: C.fg }, { t: '   the child-only cap; the lower of the two wins', c: C.comment }],
          [{ t: soloAgent(cfg) ? 'right now: the main agent only (delegation tools are off)' : `right now: the main agent plus up to ${childAgentCap(cfg)} live children`, c: C.fg }],
          [],
          [{ t: '/max-agents <n>', c: C.teal }, { t: '  main agent + up to n-1 subagents (n = 1: no delegation)', c: C.comment }],
          [{ t: '/max-agents off', c: C.teal }, { t: '  only the max_subagents limit applies', c: C.comment }],
          [{ t: 'saved as default in the global config · --session: this session only · --project: this project\'s .bs/config.json', c: C.comment }],
        ]);
      }
      case '/settings': return openSettings();
      case '/skills': return showText('Skills', skillLines(cwd, !!cfg.agentsSkills));
      case '/new': {
        setEntries([]); setUsage(null); usageRef.current = null; setExpanded(new Set());
        if (h) { setPhase('starting'); h.restart(undefined, { fresh: true }).then(() => setPhase('ready'), (e) => restartFailed(h, 'restart', e)); }
        return;
      }
      case '/resume': {
        if (busy) { notice('wait for the turn to finish (Ctrl+C stops it)', 'warn'); return; }
        if (arg) { const s = findSession(arg); if (!s) { notice(`no session matches "${arg}"`, 'warn'); return; } void resumeSession(s.id); return; }
        const list = resumeCandidates(cwd).filter((s) => s.id !== h?.sessionId);
        if (!list.length) { notice('no other saved sessions in this folder', 'warn'); return; }
        ensureWorkspaces(list);
        const items: PickItem[] = [];
        let folder = '';
        for (const s of list) {
          const where = s.cwd || cwd;
          if (where !== folder) { folder = where; items.push({ label: tildify(where), value: `group:${where}`, group: true, color: C.teal }); }
          items.push({ label: s.title.slice(0, 60), value: s.id, hint: `${new Date(s.updatedAt).toLocaleString()} · ${s.id.slice(0, 8)}` });
        }
        const index = Math.max(0, items.findIndex((it) => !it.group));
        setModal({ type: 'picker', title: `Resume · ${tildify(cwd)}`, index,
          items,
          onPick: (id) => { if (id.startsWith('group:')) return; setModal(null); void resumeSession(id); } });
        return;
      }
      case '/compact': {
        if (!h) return;
        { const u = usageRef.current; setEntries((es) => [...es, { kind: 'status', text: `${u && u.size ? `Context ${Math.round((u.used / u.size) * 100)}% full. ` : ''}Compacting…`, at: Date.now() }]); }
        void h.command('/compact').then((r) => notice((r as { text?: string } | undefined)?.text || 'conversation compacted'), (e) => notice(`compact failed: ${errorText(e)}`, 'warn'));
        return;
      }
      case '/context': {
        void (h?.bridgeStatus() ?? Promise.resolve(undefined)).then((st) => {
          const pct = usage && usage.size ? Math.round((usage.used / usage.size) * 100) : undefined;
          const L: Line[] = [
            [{ t: 'context  ', c: C.cyan }, { t: usage ? `${usage.used.toLocaleString()} / ${usage.size ? usage.size.toLocaleString() : '?'} tokens${pct !== undefined ? ` (${pct}%)` : ''}` : 'no usage reported yet', c: C.fg }],
            [{ t: 'model    ', c: C.cyan }, { t: `${cfg.model} · effort ${harness.current?.sentEffort() || 'none sent'}${cfg.effort ? ` (asked ${cfg.effort})` : ''}`, c: C.fg }],
            [{ t: 'mode     ', c: C.cyan }, { t: `${mode.id} → ${presetFor(mode, cfg.sandbox)}${cfg.sandbox ? ` (sandbox ${cfg.sandbox})` : ''}`, c: C.fg }],
            [{ t: 'network  ', c: C.cyan }, { t: presetFor(mode, cfg.sandbox) === 'danger-full-access' ? 'unrestricted (always-approve)' : st?.network === 'allowed' || (!st && cfg.toolNetwork) ? 'ALLOWED for shell commands' : 'blocked for shell commands', c: C.fg }],
            [{ t: 'hidden   ', c: C.cyan }, { t: st ? `${String(st.hidden ?? '?')} sensitive paths hidden from tools` : 'bridge not running', c: C.fg }],
            [], [{ t: '/compact frees context', c: C.comment }],
          ];
          showText('Context', L);
        });
        return;
      }
      case '/copy': {
        const m = /^(\d+)?\s*(.*)$/s.exec(arg.trim())!;
        const n = Math.max(1, Number(m[1] ?? 1));
        let answers: { text: string }[] = [...entries].reverse().filter((e) => e.kind === 'assistant' && !(e as any).stale) as Extract<Entry, { kind: 'assistant' }>[];
        { const s = sessionInfo(); const saved = s ? sessionMessages(s).filter((x) => x.role === 'assistant').reverse() : []; if (saved.length > answers.length) answers = saved; }
        const last = answers[n - 1];
        if (!last) { notice(answers.length ? `only ${answers.length} answer${answers.length === 1 ? '' : 's'} so far` : 'no answer to copy yet', 'warn'); return; }
        if (m[2]) {
          const file = resolvePath(cwd, m[2]);
          try { writeExport(last.text, file); notice(`wrote answer ${n} (${last.text.length} characters) to ${tildify(file)}`); } catch (e) { notice(errorText(e), 'warn'); }
          return;
        }
        try { notice(`copied ${last.text.length} characters (${copyToClipboard(last.text)})`); } catch (e) { notice(errorText(e), 'warn'); }
        return;
      }
      case '/export': {
        const s = sessionInfo();
        if (!s) { notice('nothing saved yet: send a prompt first', 'warn'); return; }
        const file = resolvePath(cwd, arg || `${COMMAND}-session-${s.id.slice(0, 8)}.md`);
        try { writeExport(exportMarkdown(s), file); notice(`exported to ${tildify(file)}`); } catch (e) { notice(errorText(e), 'warn'); }
        return;
      }
      case '/history': return showText('Prompt history', history.length ? [...history].reverse().map((x, i) => [{ t: `${String(i + 1).padStart(3)}  `, c: C.dark5 }, { t: x.replace(/\n/g, ' ⏎ '), c: C.fg }]) : [[{ t: 'no prompts yet', c: C.comment }]]);
      case '/recap': {
        const text = 'Give a short recap of this session so far: the goal, what was done (files changed, commands run), what is still open, and the next step. Do not run any tools.';
        if (busy || phase !== 'ready') { setQueue((q) => [...q, { text, images: [] }]); return; }
        void run(text);
        return;
      }
      case '/rename': {
        const id = h?.sessionId;
        if (!id) return;
        if (!arg) { setModal({ type: 'input', title: 'Session title', hint: 'Enter saves · Esc cancels', value: sessionInfo()?.title ?? '', secret: false, onSubmit: (t) => { setModal(null); renameSession(id, t); notice(`session renamed: ${t || '(cleared)'}`); } }); return; }
        renameSession(id, arg); notice(`session renamed: ${arg}`);
        return;
      }
      case '/delete': {
        const s = sessionInfo();
        if (!s) { notice('this session has nothing saved yet', 'warn'); return; }
        setModal({ type: 'picker', title: `Delete session ${s.id.slice(0, 8)} (${s.title || s.firstPrompt.slice(0, 40) || 'untitled'})? This cannot be undone.`, index: 1,
          items: [{ label: 'Delete it and start fresh', value: 'yes', color: C.red }, { label: 'Keep it', value: 'no' }],
          onPick: (v) => {
            setModal(null);
            if (v !== 'yes' || !h) return;
            setEntries([]); setUsage(null); usageRef.current = null; setExpanded(new Set()); setPhase('starting');
            h.restart(undefined, { fresh: true }).then(() => { try { deleteSession(s); notice(`deleted session ${s.id}`); } catch (e) { notice(errorText(e), 'warn'); } setPhase('ready'); }, (e) => restartFailed(h, 'restart', e));
          } });
        return;
      }
      case '/session-info': {
        const s = sessionInfo();
        const u = s ? sessionUsage(s) : undefined;
        const kv = (k: string, v: string): Line => [{ t: k.padEnd(10), c: C.cyan }, { t: v, c: C.fg }];
        return showText('Session', [
          kv('id', h?.sessionId ?? '(none)'), kv('title', s?.title || '(untitled)'), kv('folder', tildify(cwd)), kv('file', s ? tildify(s.file) : '(not saved yet)'),
          kv('model', `${cfg.provider} · ${cfg.model}`), kv('mode', `${mode.id} (${presetFor(mode, cfg.sandbox)})`), kv('turns', String(s?.turns ?? 0)),
          kv('tokens', u ? `${u.input.toLocaleString()} in · ${u.output.toLocaleString()} out` : '-'), [], [{ t: `resume later: ${COMMAND} --resume ${h?.sessionId ?? ''}`, c: C.comment }],
        ]);
      }
      case '/usage': {
        const s = sessionInfo();
        if (!s) { notice('no usage yet', 'warn'); return; }
        const u = sessionUsage(s);
        return showText('Usage', [
          [{ t: 'turn  input       output      models', c: C.teal }],
          ...u.turns.map((t) => [{ t: `${String(t.turn).padStart(4)}  ${t.input.toLocaleString().padEnd(11)} ${t.output.toLocaleString().padEnd(11)} ${t.models.join(', ')}`, c: C.fg }] as Line),
          [], [{ t: `total ${u.input.toLocaleString()} in · ${u.output.toLocaleString()} out · ${u.total.toLocaleString()} tokens`, c: C.fg, b: true }],
        ]);
      }
      case '/transcript': {
        const s2 = sessionInfo();
        const text = s2 ? exportMarkdown(s2) : entries.map((e) => `[${e.kind}] ${entryText(e)}`).join('\n\n');
        if (!text.trim()) { notice('nothing in this conversation yet', 'warn'); return; }
        return showText('Transcript', text.split('\n').map((l) => [{ t: l, c: C.fg }]));
      }
      case '/find': {
        const q = arg.trim().toLowerCase();
        if (!q) { notice('usage: /find <text>', 'warn'); return; }
        const hits: Line[] = [];
        // The saved session holds every prompt and answer, including those from before a resume; tool output and notices come from the screen.
        const s = sessionInfo();
        const saved = s ? sessionMessages(s).map((m) => ({ kind: m.role as string, text: m.text })) : [];
        const items = [...saved, ...entries.filter((e) => !(saved.length && (e.kind === 'user' || e.kind === 'assistant'))).map((e) => ({ kind: e.kind as string, text: entryText(e) }))];
        items.forEach((e, i) => {
          for (const l of e.text.split('\n')) if (l.toLowerCase().includes(q)) hits.push([{ t: `#${String(i + 1).padEnd(4)} ${e.kind.padEnd(10)}`, c: C.dark5 }, { t: l.trim().slice(0, 160), c: C.fg }]);
        });
        return showText(`Find "${arg.trim()}" · ${hits.length} match${hits.length === 1 ? '' : 'es'}`, hits.length ? hits : [[{ t: 'no matches', c: C.comment }]]);
      }
      case '/queue':
        return showText('Queued prompts', queue.length ? queue.map((q2, i) => [{ t: `${String(i + 1).padStart(3)}  `, c: C.dark5 }, { t: q2.text.replace(/\n/g, ' ⏎ ').slice(0, 200), c: C.fg }]) : [[{ t: 'nothing queued (prompts sent while the agent works wait here)', c: C.comment }]]);
      case '/privacy': {
        const endpoint = cfg.provider === 'openrouter' ? 'https://openrouter.ai/api/v1' : cfg.providers[cfg.provider]?.baseURL ?? '?';
        const full = presetFor(mode, cfg.sandbox) === 'danger-full-access';
        const L: Line[] = [
          [{ t: 'model calls  ', c: C.cyan }, { t: `prompts, files the agent reads, and tool output go to ${cfg.provider} (${endpoint}), and only there`, c: C.fg }],
          [{ t: 'telemetry    ', c: C.cyan }, { t: 'none: harness telemetry, feedback upload, vendor login and remote listeners are disabled', c: C.fg }],
          [{ t: 'shell tools  ', c: C.cyan }, { t: full ? 'UNSANDBOXED (always-approve): commands can reach the network and every file' : cfg.toolNetwork ? 'network ALLOWED for shell commands (tool_network = true)' : 'no network unless you approve a command; ~/.ssh, ~/.aws, browser profiles and similar are hidden', c: full || cfg.toolNetwork ? C.yellow : C.fg }],
          [{ t: 'web tools    ', c: C.cyan }, { t: webStatus(cfg, resolveKey('openrouter', cfg).source !== 'none'), c: C.fg }],
          [{ t: 'update check ', c: C.cyan }, { t: cfg.updateCheck ? 'once a day: reads the release list from GitHub (no data sent)' : 'off (auto_update = false)', c: C.fg }],
          [{ t: 'keys         ', c: C.cyan }, { t: `stored in ${tildify(paths.keys)} (0600); never read from .env files without an explicit import`, c: C.fg }],
          [{ t: 'sessions     ', c: C.cyan }, { t: `stored locally under ${tildify(paths.home)}; nothing is shared or uploaded`, c: C.fg }],
        ];
        return showText('Privacy: what leaves this computer', L);
      }
      case '/docs': {
        const key = arg.trim().toLowerCase().replace(/\.md$/, '');
        if (!key) return showText('Docs', [...Object.entries(DOCS).map(([k, f]) => [{ t: `/docs ${k.padEnd(10)}`, c: C.cyan }, { t: join(PACKAGE_ROOT, f), c: C.fg }] as Line), [], [{ t: `online: README and COMMANDS.md in the release on GitHub`, c: C.comment }]]);
        const f = DOCS[key];
        if (!f) { notice(`unknown doc ${arg.trim()}; try ${Object.keys(DOCS).join(', ')}`, 'warn'); return; }
        try { return showText(f, readFileSync(join(PACKAGE_ROOT, f), 'utf8').split('\n').map((l) => [{ t: l, c: C.fg }])); } catch (e) { notice(errorText(e), 'warn'); return; }
      }
      case '/shortcuts': openShortcuts(); return;
      case '/dashboard': openDashboard(); return;
      case '/fullscreen': setScreenMode('fullscreen'); notice('screen → fullscreen'); return;
      case '/minimal': setScreenMode('minimal'); notice('screen → minimal'); return;
      case '/rewind': notice('the saved log stays'); return command('/new');
      case '/mouse': {
        if (!mouse) { notice('mouse capture is off for this run (inline mode, --no-mouse or BS_NO_MOUSE)', 'warn'); return; }
        const on = arg === 'on' ? true : arg === 'off' ? false : !mouseActive();
        setMouse(on, (x) => process.stdout.write(x));
        notice(on ? 'mouse capture on: click blocks, wheel scrolls (Shift+drag selects text)' : 'mouse capture off: drag selects text; /mouse turns it back on');
        return;
      }
      case '/tutorial':
        return showText('Quick tips', [
          'Shift+Tab cycles the permission mode: ask (default) → plan (read-only) → auto (in-sandbox tools run) → always-approve (no sandbox).',
          'Shell commands run sandboxed and offline; BS asks before a command needs the network.',
          'Type ! on an empty prompt to run a shell command yourself (!git status).',
          'Ctrl+C (or Ctrl+X) stops the agent; Esc never does. Prompts typed while it works are queued (/queue).',
          'Ctrl+R resumes a session, Ctrl+N starts a new one, Ctrl+P opens the command list, F2 opens settings.',
          'Ctrl+E shows or hides thinking; Ctrl+T shows the plan (todo list).',
          'Attach images with Ctrl+V, @file.png, or /image <path>.',
          '/compact frees context; /context shows how much is used.',
          '/privacy lists exactly what leaves this computer.',
        ].map((t) => [{ t: ' • ', c: C.teal }, { t, c: C.fg }]));
      case '/view-plan': {
        const p = [...entries].reverse().find((e) => e.kind === 'plan') as Extract<Entry, { kind: 'plan' }> | undefined;
        if (!p) { notice('no plan in this session yet', 'warn'); return; }
        return showText('Plan', p.items.map((it) => [{ t: it.status === 'completed' ? '  ✔ ' : it.status === 'in_progress' ? '  ▸ ' : '  ○ ', c: it.status === 'completed' ? C.green : C.yellow }, { t: it.content, c: C.fg }]));
      }
      case '/login': {
        // Esc keeps whatever key is in use (env or saved); it only means "no new key".
        const has = resolveKey('openrouter', cfg).source !== 'none';
        return askForKey(() => void restartWithKeys(), has ? () => notice('login cancelled; the current key stays in use') : undefined);
      }
      case '/logout': {
        setModal({ type: 'picker', title: `Remove the saved OpenRouter key from ${tildify(paths.keys)}?`, index: 1,
          items: [{ label: 'Remove it', value: 'yes', color: C.red }, { label: 'Keep it', value: 'no' }],
          onPick: (v) => { setModal(null); if (v === 'yes') { saveKey('openrouter', undefined); notice(`OpenRouter key removed${resolveKey('openrouter', cfg).source === 'env' ? ' (an env key is still set)' : ''}`); } } });
        return;
      }
      case '/mcps': {
        const servers = Object.entries(cfg.mcpServers ?? {});
        return showText('MCP servers', servers.length ? servers.map(([n, m]: [string, any]) => [{ t: `${m.disabled ? '○' : '●'} ${n.padEnd(20)}`, c: m.disabled ? C.dark5 : C.green }, { t: m.url ?? [m.command, ...(m.args ?? [])].join(' '), c: C.fgDark }] as Line)
          : [[{ t: `no MCP servers. Add one: ${COMMAND} mcp add <name> -- <command> [args]`, c: C.comment }]]);
      }
      case '/doctor': {
        void (h?.bridgeStatus() ?? Promise.resolve(undefined)).then((st) => {
          const ok = (good: boolean, t: string): Line => [{ t: good ? '  ok   ' : '  warn ', c: good ? C.green : C.yellow }, { t, c: C.fg }];
          const preset = presetFor(mode, cfg.sandbox);
          const envHits = findEnvKeys(cfg, cwd);
          showText('Doctor', [
            ok(phase === 'ready', `agent backend ${phase}`),
            ok(!!st, st ? 'backend bridge running (shell guard, sandbox, path hiding)' : 'backend bridge not running: no network blocking or path hiding'),
            ok(preset !== 'danger-full-access', `sandbox ${preset}${preset === 'danger-full-access' ? ' (UNSANDBOXED: always-approve)' : ''}`),
            ok(!(st?.network === 'allowed' || (!st && cfg.toolNetwork)), `tool network ${st?.network === 'allowed' || (!st && cfg.toolNetwork) ? 'ALLOWED' : 'blocked'} for shell commands`),
            ok(resolveKey('openrouter', cfg).source !== 'none', `OpenRouter key ${resolveKey('openrouter', cfg).source}`),
            ok(!envHits.length, envHits.length ? `${envHits.length} key(s) in .env files not used (import: ${COMMAND} login --import-env)` : 'no unused .env keys'),
            [], [{ t: `full check: ${COMMAND} doctor`, c: C.comment }],
          ]);
        });
        return;
      }
      case '/release-notes': {
        let text = '';
        try { text = readFileSync(join(PACKAGE_ROOT, 'CHANGELOG.md'), 'utf8'); } catch { notice('no CHANGELOG.md in this install', 'warn'); return; }
        const start = text.search(new RegExp(`^## .*${VERSION.replace(/\./g, '\\.')}`, 'm'));
        const body = start >= 0 ? text.slice(start).split(/\n(?=## )/)[0] : text.slice(0, 4000);
        return showText(`Release notes · ${VERSION}`, body.split('\n').map((l) => [{ t: l, c: l.startsWith('#') ? C.teal : C.fgDark }]));
      }
      case '/thinking': setShowThinking((s) => !s); return;
      case '/about': return showText(`About ${NAME}`, CREDITS_TEXT.split('\n').map((l) => [{ t: l, c: l.startsWith('#') ? C.teal : C.fgDark }]));
      case '/quit': return quit();
      default: notice(`unknown command ${raw}. /help lists commands`, 'warn');
    }
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [cfg, mode, usage, entries, history, queue, busy, phase, noPlan, switchMode, toggleMode, switchModel, openModePicker, openModelPicker, openProviderPicker, openEffortPicker, openSettings, showText, notice, persist, addImage, addClipboard, resumeSession, sessionInfo, run, askForKey, restartWithKeys, changeSetting, unsetSetting]);
  runCommandRef.current = command;

  const quit = useCallback(() => {
    const h = harness.current;
    const id = h?.sessionId;
    void (h?.stop() ?? Promise.resolve()).finally(() => {
      syncWatch.current?.close();
      (globalThis as any).__bsExitInfo = id ? { sessionId: id, resumed: !!(globalThis as any).__bsResumed } : undefined;
      exit();
    });
  }, [exit]);
  // SIGTERM/SIGHUP (kill, timeout, closed terminal) quit the same way: stop the backend, drop a 0-turn session.
  useEffect(() => { (globalThis as any).__bsQuit = quit; return () => { (globalThis as any).__bsQuit = undefined; }; }, [quit]);

  const submit = useCallback((typed?: string) => {
    const raw = (typed ?? input).trim();
    if (!raw && !pending.length) return;
    if (raw) setHistory((h) => [raw, ...h.filter((x) => x !== raw)].slice(0, 200));
    setHistIdx(-1);
    setInput(''); setCursor(0); setDropIdx(0);
    // Whatever you send (a prompt, a /command, a !command) shows its result: the chat follows the bottom again.
    scrollChat((s) => toBottom(s));
    if (raw.startsWith('/')) { command(raw); return; }
    // Shell mode: `!cmd` runs the command yourself, like typing it in your terminal (not sent to the model).
    if (raw.startsWith('!') && raw.length > 1) {
      const cmd = raw.slice(1).trim();
      notice(`$ ${cmd}  (running in ${tildify(cwd)})`);
      execFile(process.env.SHELL || '/bin/sh', ['-c', cmd], { cwd, timeout: 120_000, maxBuffer: 4 * 1024 * 1024 }, (err, stdout, stderr) => {
        const code = err ? ((err as any).code ?? 1) : 0;
        const out = `${stdout}${stderr}`.replace(/\s+$/, '');
        showText(`$ ${cmd} · exit ${code}`, (out || '(no output)').split('\n').map((l) => [{ t: l, c: C.fg }]));
      });
      return;
    }
    // @image.png tokens and pasted/dropped image paths become attachments.
    const refs = extractImageRefs(raw, cwd);
    const imgs = [...pending];
    for (const p of refs.paths) { try { imgs.push(loadImage(p, cwd)); } catch (e) { notice(errorText(e), 'warn'); } }
    const text = refs.text || (imgs.length ? 'Describe this image.' : '');
    if (!text) return;
    setPending([]);
    if (busy || phase !== 'ready') { setQueue((q) => [...q, { text, images: imgs }]); if (busy) notice('queued, pinned above the prompt. It sends when this reply finishes. Ctrl+O sends it now.'); return; }
    void run(text, imgs);
  }, [input, pending, cwd, busy, phase, command, run, notice, showText, scrollChat]);

  const modelQ = modelSearchQuery(input);
  const modelDrop: ModelHit[] = modelQ !== null ? searchModels(modelQ, cfg) : [];
  const effortQuery = /^\/effort\s*(\S*)$/.exec(input);
  const realEfforts = reasoningFor(cfg.provider, cfg.model, cfg).levels;
  const effortDrop = effortQuery ? ['', ...realEfforts].filter((e) => !effortQuery[1] || effortLabel(e).toLowerCase().includes(effortQuery[1].toLowerCase())) : [];
  const dropdown = modelQ === null && !effortQuery ? commandMatches(COMMANDS, input) : [];

  // ---------- r20: focus, selection, shortcuts, dashboard, mouse ----------
  const flash = useCallback((text: string) => {
    const until = Date.now() + 2500;
    setToast({ text, until });
    setTimeout(() => setToast((t) => (t && t.until <= Date.now() ? null : t)), 2600).unref?.();
  }, []);
  // Block ids only mean something for this list: a new session / resume / shorter list resets the selection.
  const entryCount = useRef(0);
  useEffect(() => {
    if (entries.length < entryCount.current) { setSel(null); setExpanded(new Set()); setFocus('prompt'); }
    entryCount.current = entries.length;
  }, [entries]);
  /** What the input layer needs from the last frame: block spans, the viewport window and where the prompt sits. */
  const viewRef = useRef<{ spans: Span[]; start: number; visLen: number; promptTop: number; promptRows: number; queueTop: number; welcome: boolean; subsTop: number; subsRows: number; pin: Pin | null }>(
    { spans: [], start: 0, visLen: 0, promptTop: 0, promptRows: 0, queueTop: 0, welcome: true, subsTop: 0, subsRows: 0, pin: null });
  const spanOf = (id: string | null) => (id ? viewRef.current.spans.find((x) => x.id === id) : undefined);
  /** Mouse text selection: anchor and head in transcript [line, column]; `dragging` until the button is released. */
  /** The prompt box's scroll (first wrapped row shown) and the cursor and text it was computed for. */
  const promptView = useRef({ top: 0, cursor: 0, input: '' });
  /** A mouse selection in the prompt text: offsets into the input. */
  const pSelRef = useRef<{ anchor: number; head: number; dragging: boolean } | null>(null);
  const selRef = useRef<{ anchor: Pt; head: Pt; dragging: boolean; click: { x: number; y: number } } | null>(null);
  const [, setSelTick] = useState(0);
  const chatLinesRef = useRef<Line[]>([]);
  /** A screen cell in the chat body as [transcript line, column]. Row 1 is the header and the body starts at row 2; the gutter is column 1. */
  const chatPoint = (x: number, y: number): Pt | null => {
    const n = chatLinesRef.current.length;
    if (!n) return null;
    const row = Math.min(Math.max(y - 2, 0), bodyHRef.current - 1);
    const pin = viewRef.current.pin;
    if (pin && row < pin.rows.length) return [Math.min(pin.start + row, n - 1), Math.max(0, x - 2)];
    return [Math.min(viewRef.current.start + row, n - 1), Math.max(0, x - 2)];
  };
  /** Scroll so rows [a, b) are on screen (the head first when the block is taller than the chat). */
  const reveal = (a: number, b: number) => scrollChat((s, h) => scrollBy(s, scrollToShow(a, b, s.total, h, s.fromBottom) - s.fromBottom, h));
  const selectBlock = (id: string) => {
    setSel(id); setFocus('chat');
    const sp = spanOf(id);
    if (sp) reveal(sp.start, sp.end);
  };
  const focusChat = () => {
    const sp = viewRef.current.spans;
    if (!sp.length || modal) return;
    selectBlock(sel && spanOf(sel) ? sel : sp[sp.length - 1].id);
  };
  /** After a block opens or folds, keep its first line on screen (a long block opened at the bottom would hide its head). */
  const revealRef = useRef<string | null>(null);
  const setOpen = (id: string, open: boolean | 'toggle') => {
    if (!spanOf(id)?.toggle) return;
    revealRef.current = id;
    setExpanded((cur) => {
      const on = open === 'toggle' ? !cur.has(id) : open;
      if (on === cur.has(id)) return cur;
      return toggleBlock(cur, id);
    });
  };
  const blockOf = (id: string) => groupEntries(entries).find((b) => b.id === id);
  const blockTitle = (id: string): string => {
    const b = blockOf(id); const e = b?.entries[0];
    return !e ? 'block' : b!.type === 'tools' ? (b!.entries.length > 1 ? `${b!.entries.length} tool calls` : (e as { title: string }).title) : e.kind === 'tool' ? e.title : e.kind === 'user' ? 'your prompt' : e.kind === 'thought' ? 'thinking' : e.kind;
  };
  const openBlock = (id: string) => {
    const b = blockOf(id); if (!b) return;
    const w = Math.max(20, size.cols - 6);
    const lines: Line[] = [];
    b.entries.forEach((e, k) => { if (k) lines.push([]); lines.push(...entryLines(e, w, 0, { showThinking: true, expanded: true })); });
    showText(`${blockTitle(id)} · Esc closes`, lines);
  };
  const isSub = (e: Entry | undefined) => e?.kind === 'tool' && isSubagentTool(e);
  const isSubId = (id: string) => id.startsWith('sub:');
  const stepBlock = (dir: -1 | 1, ok: (id: string) => boolean = () => true): string | null => {
    const sp = viewRef.current.spans;
    const from = sel ? sp.findIndex((x) => x.id === sel) : -1;
    const i = stepIndex(sp.length, from < 0 ? null : from, dir, (j) => ok(sp[j].id));
    return i === null ? null : sp[i].id;
  };
  const jumpAgent = (dir: -1 | 1) => {
    if (modal) return;
    const id = stepBlock(dir, isSubId);
    if (id) return selectBlock(id);
    flash(entries.some(isSub) ? `no ${dir < 0 ? 'earlier' : 'later'} subagent` : 'no subagents in this session yet');
  };
  const openShortcuts = () => showText('Shortcuts · Esc closes', shortcutsLines(!!mouse && mouseActive()));
  const [screenMode, setScreenMode] = useState<'fullscreen' | 'minimal'>('fullscreen');
  const [dashMore, setDashMore] = useState(false);
  const dashSessions = useRef<DashSession[]>([]);
  const openDashboard = () => {
    if (modal && !(modal.type === 'picker' && modal.dashboard) && modal.type !== 'text') return;
    const h = harness.current;
    const ago = (at: number) => { const s = Math.max(0, Date.now() - at) / 1000; return s < 60 ? `${Math.round(s)}s` : s < 3600 ? `${Math.round(s / 60)}m` : s < 86400 ? `${Math.round(s / 3600)}h` : `${Math.round(s / 86400)}d`; };
    const items: PickItem[] = [
      { label: '+ New agent', value: 'new', hint: tildify(cwd), color: C.teal },
      { label: 'Open previous', value: 'resume', hint: '/resume', color: C.fgDark },
    ];
    if (busy) items.push({ label: '● this session', value: 'cur', hint: 'working · Ctrl+X stops', color: C.magenta });
    const saved = resumeCandidates(cwd).filter((x) => x.id !== h?.sessionId);
    // Each row: the chat's title, the folder it ran in, and when it last changed (the first prompt often repeats the title).
    // The whole first prompt (the stored title is cut at 72 characters), the home folder as ~.
    const home = homedir();
    const short = (t: string) => t.split(home).join('~');
    const when = (at: number) => new Date(at).toLocaleString(undefined, { month: 'short', day: 'numeric', hour: '2-digit', minute: '2-digit' });
    dashSessions.current = saved.map((sv) => ({ id: sv.id, title: short(sv.firstPrompt && sv.firstPrompt.startsWith(sv.title) ? sv.firstPrompt : sv.title), sub: `${tildify(sv.cwd || cwd)}  ·  ${when(sv.updatedAt)}`, age: ago(sv.updatedAt) }));
    let folder = '';
    for (const sv of saved) {
      const where = sv.cwd || cwd;
      if (where !== folder) {
        folder = where;
        const n = saved.filter((x) => (x.cwd || cwd) === where).length;
        items.push({ label: `${tildify(where)}  ${n}`, value: `group:${where}`, group: true, color: C.teal });
      }
      items.push({ label: `○ ${sv.title.slice(0, 48)}`, value: `ses:${sv.id}`, hint: ago(sv.updatedAt) });
    }
    const subs = entries.filter((e): e is Extract<Entry, { kind: 'tool' }> => e.kind === 'tool' && isSub(e));
    if (subs.length) items.push({ label: `Subagents  ${subs.length}`, value: 'group:subs', group: true, color: C.teal });
    for (const e of subs) items.push({ label: `  ↳ ${e.title.replace(/^subagent_?/, '') || 'subagent'}`, value: `sub:${e.id}`, hint: e.status, color: e.status === 'failed' ? C.red : C.fgDark });
    setModal({ type: 'picker', dashboard: true, title: 'Agents', index: 0, items,
      onPick: (v) => {
        setModal(null);
        if (v === 'new') command('/new');
        else if (v === 'resume') command('/resume');
        else if (v.startsWith('sub:')) { setOpen(v, true); selectBlock(v); }
        else if (v.startsWith('ses:')) void resumeSession(v.slice(4));
      } });
  };
  /** Keys while the chat has focus. Returns true when handled; false lets the key fall through to the prompt. */
  const chatKey = (ch: string, key: Record<string, boolean | undefined>): boolean => {
    const sp = viewRef.current.spans;
    if (!sp.length) { setFocus('prompt'); return false; }
    const half = Math.max(3, Math.floor(bodyHRef.current / 2));
    // The reference pager's letter keys: j/k select, h/l fold, g/G first/last block.
    if (!key.ctrl && !key.meta) {
      if (ch === 'k' || ch === 'j') key = { ...key, upArrow: ch === 'k', downArrow: ch === 'j' };
      else if (ch === 'h' || ch === 'l') key = { ...key, leftArrow: ch === 'h', rightArrow: ch === 'l' };
      else if (ch === 'g' || ch === 'G') { selectBlock(sp[ch === 'g' ? 0 : sp.length - 1].id); return true; }
    }
    if ((key.tab && !key.shift) || key.escape || ch === ' ') { setFocus('prompt'); return true; }
    if (key.upArrow || key.downArrow) {
      const id = stepBlock(key.upArrow ? -1 : 1);
      if (id) selectBlock(id); else if (key.downArrow) { setFocus('prompt'); scrollChat((s) => toBottom(s)); }
      return true;
    }
    if (key.shift && (key.leftArrow || key.rightArrow)) { const id = stepBlock(key.leftArrow ? -1 : 1, (x) => x.startsWith('user:')); if (id) selectBlock(id); return true; }
    if (key.leftArrow || key.rightArrow) { if (sel) setOpen(sel, !!key.rightArrow); return true; }
    // Enter folds / unfolds a foldable block in place (like a click); on any other block it opens the full text.
    if (key.return) { if (sel) { if (spanOf(sel)?.toggle) setOpen(sel, 'toggle'); else openBlock(sel); } return true; }
    if (ch === 'o') { if (sel) openBlock(sel); return true; }
    if (ch === '?') { openShortcuts(); return true; }
    if (key.ctrl && ch === 'u') { scrollChat((s, h) => scrollBy(s, half, h)); return true; }
    if (key.ctrl && ch === 'd') { scrollChat((s, h) => scrollBy(s, -half, h)); return true; }
    if (key.ctrl || key.meta || key.pageUp || key.pageDown || key.tab) return false;
    if (ch && !key.backspace && !key.delete) { setFocus('prompt'); return false; }
    if (key.backspace || key.delete) { setFocus('prompt'); return false; }
    return true;
  };
  const termRef = useRef<(ev: TermEvent) => void>(() => undefined);
  useEffect(() => { const f = (ev: TermEvent) => termRef.current(ev); termEvents.on('event', f); return () => { termEvents.off('event', f); }; }, []);
  /** A click on the chat: select the block under the row, and open or fold it when it has a toggle. Row 1 is the header; the chat starts at row 2. */
  const chatClick = (y: number) => {
    const v = viewRef.current;
    // A click on the pinned prompt scrolls back to it.
    if (v.pin && y - 2 >= 0 && y - 2 < v.pin.rows.length) {
      const sp = v.spans.find((x) => x.id === v.pin!.id);
      if (sp) { selectBlock(sp.id); reveal(sp.start, sp.end); }
      return;
    }
    const sp = blockAtClick(y, 2, v.start, v.visLen, v.spans);
    if (!sp) return;
    selectBlock(sp.id);
    if (sp.toggle) setOpen(sp.id, 'toggle');
  };
  termRef.current = (ev) => {
    // Approval dialogs take no mouse input and no chord: only deliberate keys answer them.
    if (modal?.type === 'permission') {
      if (ev.type !== 'mouse' || ev.kind !== 'press' || ev.button !== 0) return;
      const opts = modal.ask.options;
      const boxBottom = 1 + (viewRef.current.promptTop - 2);
      const optTop = boxBottom - opts.length - 1;
      if (ev.y < optTop || ev.y >= optTop + opts.length) return;
      const i = ev.y - optTop;
      if (i === modal.index && (!modal.armAt || Date.now() >= modal.armAt)) { modal.ask.resolve(opts[i]?.optionId ?? null); setModal(nextPerm()); return; }
      setModal({ ...modal, index: i, typed: false });
      return;
    }
    if (ev.type === 'key') {
      if (ev.name === 'ctrl+.') return openShortcuts();
      if (ev.name === 'ctrl+\\') return modal?.type === 'picker' && modal.dashboard ? setModal(null) : openDashboard();
      if (modal) return;
      return jumpAgent(ev.name === 'ctrl+[' ? -1 : 1);
    }
    if (ev.kind === 'wheel') {
      const d = ev.wheel === 'up' ? -1 : 1;
      if (modal?.type === 'picker' && modal.dashboard && screenMode === 'fullscreen') {
        return setModal({ ...modal, index: Math.max(0, Math.min(dashSessions.current.length, modal.index + d)) });
      }
      if (modal?.type === 'picker') return setModal({ ...modal, index: (modal.index + modal.items.length + d) % modal.items.length });
      const pv = viewRef.current;
      if (!modal && ev.y >= pv.promptTop && ev.y < pv.promptTop + pv.promptRows) {
        promptView.current = { ...promptView.current, top: Math.max(0, promptView.current.top + d) };
        setSelTick((t) => t + 1);
        return;
      }
      return wheelRef.current(d);
    }
    if (modal?.type === 'picker' && modal.dashboard && screenMode === 'fullscreen' && ev.kind === 'press' && ev.button === 0) {
      const n = dashSessions.current.length;
      const vis = dashMore ? n : Math.min(8, n);
      const hit = dashHit(ev.y, rows, Math.min(dashWindow(rows), n));
      // A click opens what it lands on, like a button: + New Agent starts one, a session row resumes it.
      if (hit === 'new') { setModal(null); command('/new'); return; }
      if (hit === 'input') return;
      if (typeof hit === 'number') {
        const from = Math.max(0, Math.min(modal.index, n) - dashWindow(rows));
        const s = dashSessions.current[from + hit];
        if (s) { setModal(null); void resumeSession(s.id); }
      }
      return;
    }
    // Prompt text: a press puts the cursor there and anchors a selection, a drag selects, the release copies it.
    // Typing or Backspace then replaces or deletes the selected text.
    if (!modal && ev.button === 0 && screenMode === 'fullscreen') {
      const pv = viewRef.current;
      const shown = Math.max(1, pv.promptRows - 2);
      const at = (x: number, y: number) => clickOffset(input, Math.max(1, size.cols - 8), Math.max(0, Math.min(shown - 1, y - (pv.promptTop + 1))), Math.max(0, x - 5), shown, promptView.current.top);
      const ps = pSelRef.current;
      if (ev.kind === 'press' && ev.y > pv.promptTop && ev.y < pv.promptTop + pv.promptRows - 1) {
        const o = at(ev.x, ev.y);
        setFocus('prompt'); setCursor(o);
        pSelRef.current = { anchor: o, head: o, dragging: true };
        setSelTick((t) => t + 1);
        return;
      }
      if (ev.kind === 'drag' && ps?.dragging) {
        // Dragging past the top or bottom edge scrolls the box.
        if (ev.y <= pv.promptTop) promptView.current = { ...promptView.current, top: Math.max(0, promptView.current.top - 1) };
        ps.head = at(ev.x, ev.y);
        setCursor(ps.head);
        setSelTick((t) => t + 1);
        return;
      }
      if (ev.kind === 'release' && ps?.dragging) {
        ps.dragging = false;
        if (ps.anchor === ps.head) pSelRef.current = null;
        else {
          const text = input.slice(Math.min(ps.anchor, ps.head), Math.max(ps.anchor, ps.head));
          try { notice(`copied ${text.length} characters (${copyToClipboard(text)})`, 'info'); } catch (e) { notice(errorText(e), 'warn'); }
        }
        setSelTick((t) => t + 1);
        return;
      }
    }
    // Chat text selection: a press in the chat body anchors it, a drag moves the head, and the release copies the text.
    // A press that never moved is a click, and runs on release, so a drag does not open or select a block on the way.
    if (screenMode === 'fullscreen' && !modal && !viewRef.current.welcome && ev.button === 0) {
      const s = selRef.current;
      if (ev.kind === 'press') {
        const at = ev.y >= 2 && ev.y < 2 + bodyHRef.current ? chatPoint(ev.x, ev.y) : null;
        selRef.current = at ? { anchor: at, head: at, dragging: true, click: { x: ev.x, y: ev.y } } : null;
        setSelTick((t) => t + 1);
        if (at) return;
      } else if (ev.kind === 'drag' && s?.dragging) {
        s.head = chatPoint(ev.x, ev.y) ?? s.head;
        setSelTick((t) => t + 1);
        return;
      } else if (ev.kind === 'release' && s?.dragging) {
        s.dragging = false;
        const { a, b } = normalizeSel(s.anchor, s.head);
        if (a[0] === b[0] && a[1] === b[1]) { selRef.current = null; chatClick(s.click.y); }
        else {
          const text = selectedText(chatLinesRef.current, a, b);
          if (text) { try { notice(`copied ${text.length} characters (${copyToClipboard(text)})`, 'info'); } catch (e) { notice(errorText(e), 'warn'); } } else selRef.current = null;
        }
        setSelTick((t) => t + 1);
        return;
      }
    }
    // The header's [Dashboard] label: first row, right end (headerLine puts it there).
    if (ev.kind === 'press' && ev.button === 0 && ev.y === 1 && ev.x >= cols - 14) return openDashboard();
    if (ev.kind !== 'press' || ev.button !== 0 || modal) return;
    const v = viewRef.current;
    if (queue.length && ev.y >= v.queueTop && ev.y < v.queueTop + queue.length) {
      const i = ev.y - v.queueTop;
      const op = sendNow(queue, i);
      if (!op) return;
      skipDrain.current = true;
      setQueue(op.items); setQIndex(op.index);
      scrollChat((s) => toBottom(s));
      void harness.current?.cancel().finally(() => { void run(op.item.text, op.item.images, { force: true }); });
      return;
    }
    if (ev.y >= v.promptTop && ev.y < v.promptTop + v.promptRows) {
      setFocus('prompt');
      // Border + padding + "› " is 4 cells, so the text starts at column 5.
      const line = ev.y - (v.promptTop + 1);
      if (line >= 0) setCursor(clickOffset(input, Math.max(1, size.cols - 8), line, Math.max(0, ev.x - 5), Math.max(1, v.promptRows - 2), promptView.current.top));
      return;
    }
    // The running-subagents section above the prompt folds and unfolds on a click.
    if (v.subsRows && ev.y >= v.subsTop && ev.y < v.subsTop + v.subsRows) { setSubsOpen((o) => !o); return; }
    if (v.welcome) return;
    chatClick(ev.y);
  };

  const inputRef = useRef<(ch: string, key: Record<string, boolean | undefined>) => void>(() => undefined);
  useInput(useCallback((ch, key) => inputRef.current(ch, key), []));
  inputRef.current = (ch, key) => {
    if (ch && /\[<\d+;\d+;\d+[Mm]/.test(ch)) return;
    // B41: a bracketed paste (any length, even one character) is text. It never answers a dialog, never submits.
    const pasted = currentPaste();
    if (pasted !== null) {
      const text = pasted.replace(/\r\n?/g, '\n').replace(/\x1b\[[0-9;?]*[ -\/]*[@-~]/g, '').replace(/[\x00-\x08\x0b-\x1f\x7f]/g, '');
      if (!text) return;
      if (modal?.type === 'permission') {
        const pend = hotRef.current && hotRef.current.ask === modal.ask ? hotRef.current : null;
        if (hotRef.current) { clearTimeout(hotRef.current.timer); hotRef.current = null; }
        const pre = (modal.confirm?.fromKey ? 'a' : '') + (pend ? pend.ch : '');
        const v = input.slice(0, cursor) + pre + text + input.slice(cursor);
        setInput(v); setCursor(cursor + pre.length + text.length);
        return setModal({ ...modal, confirm: undefined, typed: true, note: 'pasted text goes to the input box (a paste never answers)' });
      }
      if (modal?.type === 'input') { if (!modal.busy) setModal({ ...modal, value: modal.value + text.replace(/\n/g, ''), error: undefined }); return; }
      if (modal) return;
      setFocus('prompt');
      if (text.length > 3 && !input.startsWith('/')) {
        const t = text.trim();
        const p = cleanPath(t, cwd);
        if (isImagePath(p) && existsSync(p) && !/\s/.test(t.replace(/\\ /g, '').replace(/^(['"]).*\1$/, 'x'))) { addImage(t); return; }
      }
      setInput(input.slice(0, cursor) + text + input.slice(cursor)); setCursor(cursor + text.length); setDropIdx(0);
      return;
    }
    // Modal handling first.
    if (modal) {
      if (modal.type === 'permission') {
        // B39: typing while an approval dialog is open is text for the input box, never an answer. Only y / a / n
        // as the first key (empty input, nothing typed since the dialog opened or since ↑/↓), Enter under the same
        // condition, or Esc (reject) answer it. Enter after typing queues the text; the dialog keeps waiting.
        const opts = modal.ask.options;
        const armed = !modal.armAt || Date.now() >= modal.armAt;
        const choose = (id: string | null) => { modal.ask.resolve(id); setModal(nextPerm()); };
        const typeIn = (text: string, note?: string) => {
          const clean = text.replace(/\r\n?/g, '\n');
          const v = input.slice(0, cursor) + clean + input.slice(cursor);
          setInput(v); setCursor(cursor + clean.length);
          setModal({ ...modal, confirm: undefined, typed: true, note: note ?? 'typing goes to the input box' });
          return v;
        };
        const queueText = (text: string) => {
          const t = text.trim();
          setInput(''); setCursor(0);
          if (!t) { setModal({ ...modal, confirm: undefined, typed: true, note: 'Enter does not answer after typing' }); return; }
          setHistory((h) => [t, ...h.filter((x) => x !== t)].slice(0, 200));
          setQueue((q) => [...q, { text: t, images: [] }]);
          setModal({ ...modal, confirm: undefined, typed: true, note: `queued "${t.slice(0, 40)}${t.length > 40 ? '…' : ''}" (sends after this turn)` });
        };
        // v0.2.13: a first-key y / a / n is held for approval_key_window_ms. Another printable key in that window
        // makes the whole thing typed text ("add a test", "yes but", "no wait"); Enter, or the window ending, answers.
        const pend = hotRef.current && hotRef.current.ask === modal.ask ? hotRef.current : null;
        if (hotRef.current && !pend) { clearTimeout(hotRef.current.timer); hotRef.current = null; }
        const drop = () => { if (pend) { clearTimeout(pend.timer); hotRef.current = null; } return pend ? pend.ch : ''; };
        const hot: Record<string, string[]> = { y: ['allow_once'], a: ['allow_always'], n: ['reject_once', 'reject_always'] };
        const hotOpt = (c: string) => hot[c] ? opts.find((x) => hot[c].includes(x.kind)) : undefined;
        type PermModal = Extract<Modal, { type: 'permission' }>;
        // B42: "allow always" never answers in one step; it opens the confirm (No preselected).
        const confirmOf = (optionId: string, fromKey: boolean): AlwaysConfirm => ({ optionId, yes: false, fromKey, armAt: armAt() });
        const answer = (cur: PermModal, o: PermOpt | undefined) => {
          if (o && o.kind === 'allow_always') return setModal({ ...cur, confirm: confirmOf(o.optionId, false), typed: false, note: undefined });
          cur.ask.resolve(o?.optionId ?? null); setModal(nextPerm());
        };
        // Hold a single key for the key window; act on it when nothing else arrives (or on Enter, handled below).
        const hold = (c: string, act: (cur: PermModal) => void, note: string) => {
          const win = Math.min(Math.max(cfgRef.current.approvalKeyWindowMs ?? 250, 0), 5000);
          if (win <= 0) return act(modal);
          const ask = modal.ask;
          // When the window ends, let keys already waiting on stdin be read first (setImmediate runs after the
          // I/O poll), so a busy process never answers for a key that arrived in time but was not handled yet.
          const timer = setTimeout(() => setImmediate(() => {
            if (hotRef.current?.ask !== ask) return;
            hotRef.current = null;
            const cur = modalRef.current;
            if (cur?.type !== 'permission' || cur.ask !== ask) return;
            act(cur);
          }), win);
          hotRef.current = { ask, ch: c, timer };
          setModal({ ...modal, note });
        };
        const conf = modal.confirm;
        if (conf) {
          const confArmed = Date.now() >= conf.armAt;
          const back = (cur: PermModal, note: string) => setModal({ ...cur, confirm: undefined, note });
          const yes = (cur: PermModal) => { cur.ask.resolve(conf.optionId); setModal(nextPerm()); };
          if (key.escape) { drop(); return back(modal, 'allow always cancelled'); }
          if (key.upArrow || key.downArrow || key.leftArrow || key.rightArrow) {
            if (!confArmed) return;
            drop();
            return setModal({ ...modal, confirm: { ...conf, yes: !conf.yes }, note: undefined });
          }
          if (key.return && pend && ch.length <= 1) { drop(); return pend.ch === 'y' ? yes(modal) : back(modal, 'not allowed always'); }
          if (key.return && !(ch.length > 1)) { if (!confArmed) return; return conf.yes ? yes(modal) : back(modal, 'not allowed always'); }
          if (key.backspace || key.delete || (key.ctrl && ch === 'u')) { if (pend) { drop(); return setModal({ ...modal, note: 'answer cancelled' }); } return; }
          if (!ch || key.ctrl || key.meta || key.tab) return;
          if (ch.length === 1 && confArmed && !pend && (ch === 'y' || ch === 'n')) {
            return hold(ch, ch === 'y' ? yes : (cur) => back(cur, 'not allowed always'), ch === 'y' ? 'y: allow always, unless you keep typing' : 'n: back, unless you keep typing');
          }
          // Anything else is typing: the confirm closes, the approval keeps waiting, and the text goes to the input
          // box, with the 'a' that opened the confirm ("a" + "dd a test" is the message "add a test").
          const pre = (conf.fromKey ? 'a' : '') + drop();
          if (/^[^\r\n]+\r$/.test(ch) && !input.endsWith('\\')) return queueText(input.slice(0, cursor) + pre + ch.slice(0, -1) + input.slice(cursor));
          typeIn(pre + ch);
          return;
        }
        if (key.escape) { drop(); return choose(opts.find((o) => o.kind.startsWith('reject'))?.optionId ?? null); }
        if (key.upArrow || key.downArrow) {
          if (!armed) return;
          drop();
          return setModal({ ...modal, index: (modal.index + (key.upArrow ? opts.length - 1 : 1)) % opts.length, typed: false, note: input ? modal.note : undefined });
        }
        if (key.return && pend && ch.length <= 1) { drop(); return answer(modal, hotOpt(pend.ch)); }
        const fresh = !modal.typed && !input && !pend;
        if (key.return && !(ch.length > 1)) {
          // The highlighted row is the answer. Arrowing first is not required.
          if (fresh) return answer(modal, opts[modal.index]);
          return queueText(input);
        }
        if (key.backspace || key.delete) {
          if (pend) { drop(); return setModal({ ...modal, typed: true, note: 'answer cancelled' }); }
          if (cursor === 0) return;
          setInput(input.slice(0, cursor - 1) + input.slice(cursor)); setCursor(cursor - 1);
          return setModal({ ...modal, typed: true });
        }
        if (key.ctrl && ch === 'u') { if (pend) { drop(); return setModal({ ...modal, typed: true }); } setInput(input.slice(cursor)); setCursor(0); return setModal({ ...modal, typed: true }); }
        if (!ch || key.ctrl || key.meta || key.tab) return;
        // One typed line plus Enter in a single chunk (fast typing, `tmux send-keys "text" Enter`): queue it.
        if (/^[^\r\n]+\r$/.test(ch) && ch.length > 1 && !input.endsWith('\\')) { const pre = drop(); return queueText(input.slice(0, cursor) + pre + ch.slice(0, -1) + input.slice(cursor)); }
        // A single key only (never a pasted chunk), as the first key of an armed dialog.
        if (ch.length === 1 && fresh && armed) {
          const o = hotOpt(ch);
          if (o) {
            const always = o.kind === 'allow_always';
            return hold(ch, always ? (cur) => setModal({ ...cur, confirm: confirmOf(o.optionId, true), typed: false, note: undefined }) : (cur) => answer(cur, o),
              always ? 'a: asks "allow always?" next, unless you keep typing' : `${ch}: ${o.name ?? o.kind}, unless you keep typing`);
          }
        }
        const pre = drop();
        if (pre) { typeIn(pre + ch); return; }
        // Anything else, including a hotkey typed before the dialog armed, a hotkey after other typing, or a paste, is text.
        typeIn(ch);
        return;
      }
      if (modal.type === 'picker' && modal.dashboard) {
        if (ch === '\x1c') return setModal(null);
        if (key.ctrl && ch === 'x') { if (busy) { void harness.current?.cancel(); setQueue([]); flash('stopping the turn'); } return setModal(null); }
        if (ch === '?' && !input) return openShortcuts();
      }
      // Debounce: ignore everything but Esc until the dialog has been on screen for DIALOG_ARM_MS.
      if (modal.type === 'picker' && modal.armAt && Date.now() < modal.armAt && !key.escape) return;
      if (modal.type === 'picker' && modal.dashboard && screenMode === 'fullscreen') {
        const last = dashSessions.current.length;
        const arrow = key.upArrow || key.downArrow || key.pageUp || key.pageDown || ch === '\x1b[A' || ch === '\x1b[B' || ch === '\x1bOA' || ch === '\x1bOB';
        if (arrow) {
          const d = key.upArrow || key.pageUp || ch === '\x1b[A' || ch === '\x1bOA' ? -1 : 1;
          const step = key.pageUp || key.pageDown ? 8 : 1;
          return setModal({ ...modal, index: Math.max(0, Math.min(last, modal.index + d * step)) });
        }
        if (key.escape && ch !== '\x1b[' && !ch.startsWith('\x1b[')) return setModal(null);
        if (key.tab) return;
        if (key.return && !input.trim()) {
          if (modal.index === 0) { setModal(null); command('/new'); return; }
          const s = dashSessions.current[modal.index - 1];
          if (s) { setModal(null); void resumeSession(s.id); }
          return;
        }
        if (key.return && input.trim()) {
          if (input.trim().startsWith('/')) { const line = input.trim(); setInput(''); setCursor(0); if (line === '/quit' || line === '/exit' || line === '/q') setModal(null); return command(line); }
          setModal(null); return submit(input);
        }
        if (key.backspace || key.delete) { if (cursor > 0) { setInput(input.slice(0, cursor - 1) + input.slice(cursor)); setCursor(cursor - 1); } return; }
        if (key.leftArrow) { setCursor(Math.max(0, cursor - 1)); return; }
        if (key.rightArrow) { setCursor(Math.min(input.length, cursor + 1)); return; }
        if (key.ctrl && ch === 'a') { setCursor(0); return; }
        if (key.ctrl && ch === 'e') { setCursor(input.length); return; }
        if (key.ctrl && ch === 'u') { setInput(input.slice(cursor)); setCursor(0); return; }
        if (key.ctrl && ch === 'k') { setInput(input.slice(0, cursor)); return; }
        if (key.ctrl && ch === 'w') { const b = input.slice(0, cursor).replace(/\S+\s*$/, ''); setInput(b + input.slice(cursor)); setCursor(b.length); return; }
        // Only printable text is typed: an unknown key's escape sequence never lands in the box.
        const text = ch.replace(/[\x00-\x1f\x7f]/g, '');
        if (text && !key.ctrl && !key.meta && !ch.startsWith('\x1b') && !/^\[[0-9;<]*[A-Za-z~]$/.test(ch)) {
          setInput(input.slice(0, cursor) + text + input.slice(cursor));
          setCursor(cursor + text.length);
        }
        return;
      }
      if (modal.type === 'picker' && !isDialogKeyChunk(ch, key)) return;
      if (modal.type === 'picker') {
        if (key.escape) return modal.onCancel ? modal.onCancel() : setModal(null);
        const step = (dir: number, count = 1) => {
          if (!modal.items.length) return modal.index;
          let i = modal.index;
          let left = count;
          for (let n = 0; n < modal.items.length && left > 0; n++) {
            i = (i + dir + modal.items.length) % modal.items.length;
            if (!modal.items[i]?.group) left--;
          }
          return i;
        };
        if (key.upArrow) return setModal({ ...modal, index: step(-1) });
        if (key.pageUp) return setModal({ ...modal, index: step(-1, 8) });
        if (key.downArrow || key.tab) return setModal({ ...modal, index: step(1) });
        if (key.pageDown) return setModal({ ...modal, index: step(1, 8) });
        if (key.return) { const it = modal.items[modal.index]; if (it && !it.group) modal.onPick(it.value); return; }
        return;
      }
      if (modal.type === 'text') {
        if (key.escape || key.return || ch === 'q') return setModal(null);
        if (key.downArrow || key.pageDown) return setModal({ ...modal, offset: Math.min(Math.max(0, modal.lines.length - 5), modal.offset + (key.pageDown ? 10 : 1)) });
        if (key.upArrow || key.pageUp) return setModal({ ...modal, offset: Math.max(0, modal.offset - (key.pageUp ? 10 : 1)) });
        return;
      }
      if (modal.type === 'input') {
        if (modal.busy) return;
        if (key.escape) return modal.onCancel ? modal.onCancel() : setModal(null);
        if (key.return) return modal.onSubmit(modal.value.trim());
        if (key.backspace || key.delete) return setModal({ ...modal, value: modal.value.slice(0, -1), error: undefined });
        if (key.ctrl && ch === 'u') return setModal({ ...modal, value: '' });
        // A paste or a fast "text + Enter" can arrive as one chunk ending in \r or \n (key.return unset): that Enter submits too.
        if (ch && !key.ctrl && !key.meta) {
          const r = inputDialogChunk(modal.value, ch);
          if ('submit' in r) return modal.onSubmit(r.submit);
          return setModal({ ...modal, value: r.value, error: undefined });
        }
        return;
      }
    }

    if (key.ctrl && ch === 'c') {
      // Like the reference pager: with a draft, Ctrl+C clears it first; on an empty prompt it stops the turn.
      if (input) { setInput(''); setCursor(0); setHistIdx(-1); return; }
      if (busy) { void harness.current?.cancel(); setQueue([]); flash('stopping the turn'); return; }
      const now = Date.now();
      if (now - lastCtrlC < 1500) return quit();
      setLastCtrlC(now);
      notice('press Ctrl+C again to exit');
      return;
    }
    if (key.ctrl && ch === 'x') { if (busy) { void harness.current?.cancel(); setQueue([]); flash('stopping the turn'); } else openShortcuts(); return; }
    if (ch === '\x1c') { openDashboard(); return; }
    if (ch === '\x1d') { jumpAgent(1); return; }
    if (focus === 'chat' && chatKey(ch, key)) return;
    if (key.ctrl && ch === 'd') { if (!input) quit(); return; }
    if (key.ctrl && ch === 'q') { quit(); return; }
    if (key.ctrl && ch === 's') {
      if (input) { stash.current = input; setInput(''); setCursor(0); setHistIdx(-1); flash('draft stashed · Ctrl+S restores it'); }
      else if (stash.current !== null) { const v = stash.current; stash.current = null; setInput(v); setCursor(v.length); flash('draft restored'); }
      else flash('nothing stashed · Ctrl+S on a draft stashes it');
      return;
    }
    if (key.escape) {
      // Esc never stops a turn (Ctrl+C / Ctrl+X do). It closes a menu, and Esc Esc clears a draft (Ctrl+S brings it back).
      if (dropdown.length || modelDrop.length || effortDrop.length) { setInput(''); setCursor(0); setDropIdx(0); return; }
      if (input) {
        const now = Date.now();
        if (now - escAt.current < ESC_ESC_MS) { stash.current = input; setInput(''); setCursor(0); setHistIdx(-1); escAt.current = 0; flash('prompt cleared · Ctrl+S restores it'); }
        else { escAt.current = now; flash('Esc again to clear the prompt'); }
        return;
      }
      if (busy) flash('Esc doesn\'t stop the turn · Ctrl+C or Ctrl+X stops it');
      return;
    }
    if (key.tab && key.shift) {
      let n = nextMode(cfg.mode).id; if (noPlan && n === 'plan') n = nextMode(n).id;
      let after = nextMode(n).id; if (noPlan && after === 'plan') after = nextMode(after).id;
      void switchMode(n, after); return;
    }
    if (key.ctrl && ch === 'e') { setShowThinking((s) => !s); return; }
    if (key.ctrl && ch === 't') { command('/view-plan'); return; }
    if ((key.ctrl && ch === 'o') || ch === '\x0f') {
      const target = injectTarget(input, queue.length, qIndex < 0 ? 0 : qIndex);
      if (!target) return;
      if (target.kind === 'composer') {
        const text = input.trim();
        if (text.startsWith('/')) { submit(); return; }
        setInput(''); setCursor(0); setHistory((h) => [text, ...h.filter((x) => x !== text)].slice(0, 200));
        skipDrain.current = true;
        scrollChat((s) => toBottom(s));
        void harness.current?.cancel().finally(() => { void run(text, pending, { force: true }); });
        setPending([]);
        return;
      }
      const op = sendNow(queue, target.index);
      if (!op) return;
      skipDrain.current = true;
      setQueue(op.items); setQIndex(op.index); setInput(''); setCursor(0);
      scrollChat((s) => toBottom(s));
      void harness.current?.cancel().finally(() => { void run(op.item.text, op.item.images, { force: true }); });
      return;
    }
    if (key.ctrl && ch === 'n') { command('/new'); return; }
    if (key.ctrl && ch === 'r') { command('/resume'); return; }
    if (key.ctrl && ch === 'p') { setInput('/'); setCursor(1); setDropIdx(0); return; }
    if (key.ctrl && ch === 'v') { addClipboard(); return; }
    if (key.ctrl && ch === 'l') { scrollChat((s) => toBottom(s)); (stdout as unknown as { invalidate?: () => void }).invalidate?.(); return; }
    if (key.pageUp) { scrollChat((s, h) => scrollBy(s, pageRows(h), h)); return; }
    if (key.pageDown) { scrollChat((s, h) => scrollBy(s, -pageRows(h), h)); return; }

    if (effortDrop.length) {
      if (key.upArrow) { setDropIdx((i) => (i + effortDrop.length - 1) % effortDrop.length); return; }
      if (key.downArrow) { setDropIdx((i) => (i + 1) % effortDrop.length); return; }
      if (key.return || key.tab) {
        const v = effortDrop[dropIdx % effortDrop.length];
        setInput(''); setCursor(0); setDropIdx(0);
        if (v !== undefined) command(`/effort ${v === '' ? 'default' : v}`);
        return;
      }
    }
    if (modelDrop.length) {
      if (key.upArrow) { setDropIdx((i) => (i + modelDrop.length - 1) % modelDrop.length); return; }
      if (key.downArrow) { setDropIdx((i) => (i + 1) % modelDrop.length); return; }
      // A bare "/model" + Enter, with no row picked, opens the picker. It used to switch to the list's first model.
      if (key.return && modelQ === '' && dropIdx === 0) { setInput(''); setCursor(0); command(input.trim()); return; }
      if (key.return || key.tab) {
        const hit = modelDrop[dropIdx % modelDrop.length];
        setInput(''); setCursor(0); setDropIdx(0);
        if (hit) void switchModel(hit.provider, hit.id);
        return;
      }
    }
    if (dropdown.length) {
      if (key.upArrow) { setDropIdx((i) => (i + dropdown.length - 1) % dropdown.length); return; }
      if (key.downArrow) { setDropIdx((i) => (i + 1) % dropdown.length); return; }
      if (key.tab) { const c = dropdown[dropIdx % dropdown.length]; if (c) { setInput(c.name + ' '); setCursor(c.name.length + 1); } return; }
      if (key.return) {
        const c = dropdown[dropIdx % dropdown.length];
        if (c && !isExactCommand(input.trim())) { setInput(''); setCursor(0); setDropIdx(0); command(c.name); return; }
      }
    }
    if (key.return) {
      if (input.endsWith('\\')) { const v = input.slice(0, -1) + '\n'; setInput(v); setCursor(v.length); return; }
      const qi = enterQueue(input, queue.length, qIndex, busy);
      if (qi !== null) {
        const op = sendNow(queue, qi);
        if (!op) return;
        skipDrain.current = true;
        setQueue(op.items); setQIndex(op.index);
        scrollChat((s) => toBottom(s));
        void harness.current?.cancel().finally(() => { void run(op.item.text, op.item.images, { force: true }); });
        return;
      }
      return submit();
    }
    if (key.tab && !key.shift) { focusChat(); return; }
    if (!input && queue.length && !key.ctrl && !key.meta) {
      const enter = qIndex < 0 && (key.upArrow || ch === 'k');
      const act = enter ? 'up' : qIndex >= 0 ? queueAction(key, ch) : null;
      if (act === 'up' || act === 'down') { setQIndex(moveQueue(queue.length, qIndex, act === 'up' ? -1 : 1)); return; }
      if (act === 'leave') { setQIndex(-1); return; }
      if (act === 'send-now') {
        const op = sendNow(queue, qIndex);
        if (!op) return;
        skipDrain.current = true;
        setQueue(op.items); setQIndex(op.index);
        void harness.current?.cancel().finally(() => { void run(op.item.text, op.item.images, { force: true }); });
        return;
      }
      if (act === 'edit') {
        const op = editQueue(queue, qIndex);
        if (!op) return;
        setQueue(op.items); setQIndex(op.index); setInput(op.text); setCursor(op.text.length); setPending(op.item.images);
        return;
      }
      if (act === 'remove') {
        const op = removeQueue(queue, qIndex);
        if (!op) return;
        setQueue(op.items); setQIndex(op.index);
        return;
      }
    }
    // A selection in the prompt: Backspace deletes it, typed text replaces it, Esc drops it, other keys act as usual.
    const ps = pSelRef.current;
    if (ps && ps.anchor !== ps.head && !ps.dragging) {
      const s0 = Math.min(ps.anchor, ps.head), s1 = Math.max(ps.anchor, ps.head);
      pSelRef.current = null;
      if (key.backspace || key.delete) { setInput(input.slice(0, s0) + input.slice(s1)); setCursor(s0); return; }
      if (key.escape) { setSelTick((t) => t + 1); return; }
      if (ch && !key.ctrl && !key.meta && !key.return && !key.tab && /^[^\x00-\x1f\x7f]+$/.test(ch)) { setInput(input.slice(0, s0) + ch + input.slice(s1)); setCursor(s0 + ch.length); return; }
    }
    if (key.upArrow || key.downArrow) {
      const r = historyKey({ input, cursor, histIdx, draft: histDraft.current }, key.upArrow ? 'up' : 'down', history, Math.max(40, size.cols) - 8);
      if (r) { histDraft.current = r.draft; if (r.input !== input) setInput(r.input); setCursor(r.cursor); setHistIdx(r.histIdx); return; }
      // Nothing older to show: ↑ on an empty prompt walks into the chat instead.
      if (key.upArrow && !input) focusChat();
      return;
    }
    if (key.leftArrow) { setCursor((c) => Math.max(0, c - 1)); return; }
    if (key.rightArrow) { setCursor((c) => Math.min(input.length, c + 1)); return; }
    if (key.ctrl && ch === 'a') { setCursor(0); return; }
    // Ctrl+U (Cmd+Backspace in most Mac terminals): to the start of this line. Ctrl+K: to its end.
    if (key.ctrl && ch === 'u') { const r = deleteLineBefore(input, cursor); setInput(r.text); setCursor(r.cursor); return; }
    if (key.ctrl && ch === 'k') { const end = input.indexOf('\n', cursor); setInput(input.slice(0, cursor) + (end < 0 ? '' : input.slice(end === cursor ? end + 1 : end))); return; }
    // Ctrl+W and Option+Backspace: the word before the cursor.
    if ((key.ctrl && ch === 'w') || ((key.backspace || key.delete) && key.meta)) { const r = deleteWordBefore(input, cursor); setInput(r.text); setCursor(r.cursor); return; }
    // Option+←/→ (sent as Esc b / Esc f): a word left or right.
    if (key.meta && (ch === 'b' || ch === 'f')) {
      if (ch === 'b') { const m = /\S+\s*$/.exec(input.slice(0, cursor)); setCursor(m ? m.index : 0); }
      else { const m = /^\s*\S+/.exec(input.slice(cursor)); setCursor(m ? cursor + m[0].length : input.length); }
      return;
    }
    if (key.backspace || key.delete) {
      if (cursor === 0) return;
      setInput(input.slice(0, cursor - 1) + input.slice(cursor)); setCursor(cursor - 1); return;
    }
    if (ch && !key.ctrl && !key.meta && !key.tab) {
      // A pasted or dropped image file path attaches the image instead of typing the path.
      if (ch.length > 3 && !input.startsWith('/')) {
        const t = ch.trim();
        const p = cleanPath(t, cwd);
        if (isImagePath(p) && existsSync(p) && !/\s/.test(t.replace(/\\ /g, '').replace(/^(['"]).*\1$/, 'x'))) { addImage(t); return; }
      }
      // `tmux send-keys "text" Enter` (and other scripted input) arrives as one chunk "text\r": one line plus a
      // final Enter is typing, not a paste, so it submits. A multi-line paste keeps its newlines.
      const typedLine = /^[^\r\n]+\r$/.exec(ch);
      if (typedLine && ch.length > 1 && !input.endsWith('\\')) {
        const full = input.slice(0, cursor) + ch.slice(0, -1) + input.slice(cursor);
        setInput(full); setCursor(full.length);
        return submit(full);
      }
      const clean = ch.replace(/\r\n?/g, '\n');
      setInput(input.slice(0, cursor) + clean + input.slice(cursor)); setCursor(cursor + clean.length); setDropIdx(0);
    }
  };

  // ---------- layout ----------
  const cols = Math.max(40, size.cols);
  const rows = Math.max(16, size.rows);
  // Fullscreen paints every row at a fixed position (screen.ts), so the app may use all of them. The inline
  // fallback keeps one row free: Ink's own repaint ends with a newline that would scroll a full screen.
  const frameH = fullscreen ? rows : rows - 1;
  const innerW = cols - 2;
  const welcome = entries.filter((e) => e.kind !== 'notice').length === 0 && !modal;

  // The box grows to PROMPT_MAX rows, then scrolls: it follows the cursor, and the wheel over it scrolls it.
  const promptMax = Math.max(3, Math.min(10, Math.floor(rows / 3)));
  const pSel = pSelRef.current && pSelRef.current.anchor !== pSelRef.current.head ? [Math.min(pSelRef.current.anchor, pSelRef.current.head), Math.max(pSelRef.current.anchor, pSelRef.current.head)] as [number, number] : undefined;
  const promptAll = promptRender(input, cursor, innerW - 4, !!modal || phase === 'starting', pSel);
  {
    const cr = cursorRow(input, cursor, Math.max(1, cols - 8));
    const follow = promptView.current.cursor !== cursor || promptView.current.input !== input;
    const top = follow ? promptWindow(promptView.current.top, cr.row, promptAll.length, promptMax) : Math.max(0, Math.min(promptView.current.top, promptAll.length - promptMax));
    promptView.current = { top, cursor, input };
  }
  const promptLines = promptAll.slice(promptView.current.top, promptView.current.top + promptMax);
  const dropOpen = !modal && !!(modelDrop.length || effortDrop.length || dropdown.length);
  const dropCount = effortDrop.length || modelDrop.length || dropdown.length;
  const dropH = dropOpen ? Math.min(8, dropCount) : 0;
  const modelAt = modelDrop.length ? dropIdx % modelDrop.length : 0;
  const modelFrom = Math.max(0, Math.min(modelAt, Math.max(0, modelDrop.length - 8)));
  const dropAt = dropdown.length ? dropIdx % dropdown.length : 0;
  const dropFrom = Math.max(0, Math.min(dropAt, Math.max(0, dropdown.length - 8)));
  const attachLine: Line | null = pending.length ? [{ t: '  ⧉ ', c: C.teal }, { t: pending.map(describeAttachment).join('  ·  '), c: C.fgDark }, { t: '   /image clear', c: C.dark3 }] : null;
  const promptH = promptLines.length + 2 + (attachLine ? 1 : 0);
  // S2: an unmissable red banner while always-approve is on (from --yolo, or switched to).
  const now = Date.now();
  const subModel = cfg.subagentModel?.mode === 'fixed' ? cfg.subagentModel.model : cfg.model;
  const subs = useMemo(() => runningSubagents(entries, subModel), [entries, subModel]);
  const activity = busy ? currentActivity(entries, now, cwd) : undefined;
  const chromeLines: Line[] = [];
  if (busy) chromeLines.push(taskLine({ label: activity?.label ?? 'Working', labelMs: now - (activity?.since ?? turnStart.current), turnMs: now - turnStart.current, tokens: usage?.used, width: innerW, tick }));
  const subsAt = chromeLines.length;
  if (subs.length && !modal) chromeLines.push(...subagentSection(subs, subsOpen, innerW, now, tick));
  const queueChrome = queue.length ? queue.length + 1 : 0;
  const bodyH = Math.max(3, frameH - 1 /*header*/ - promptH - dropH - chromeLines.length - queueChrome - (attachLine ? 1 : 0) - 1 /*footer*/ - (fullscreen ? 0 : 1) /*safety*/);
  bodyHRef.current = bodyH;

  // #11's grouped blocks, as ChatViewport rows. Finished blocks are memoized inside the renderer, so a spinner
  // tick or a new chunk re-renders only the live tail, never the history above it.
  const renderer = useRef(createTranscriptRenderer((e, w, t) => entryLines(e, w, t, { showThinking: false })));
  const rendered = useMemo(() => transcriptRows(entries, { width: innerW - 1, tick, now: Date.now(), expanded, expandAll: showThinking, cwd, subagentModel: subModel }, renderer.current),
    [entries, innerW, tick, showThinking, expanded, cwd, subModel]);
  const transcript: Line[] = rendered.lines;
  chatLinesRef.current = transcript;
  /** Line spans of the blocks, for click/Enter → `toggleBlockId(blockAtLine(spans, row).id)`. */
  const spans: Span[] = rendered.spans;

  // Re-sync the scroll position with the transcript's row count: follow the stream at the bottom, hold still
  // (and count new rows) when scrolled up.
  const scrollState = scrollRef.current = syncTotal(scrollRef.current, transcript.length, bodyH);
  const win = windowOf(scrollState, bodyH);
  const pin = modal || welcome ? null : pinnedPrompt(transcript, spans, win.start, bodyH);
  transcriptRef.current = { spans, length: transcript.length, bodyH, scroll: scrollState.fromBottom, start: win.start, toggle: toggleBlockId, setSubsOpen };

  // After a block opens or folds, keep its first row on screen (a long block opened at the bottom would hide its head).
  useEffect(() => {
    const id = revealRef.current; revealRef.current = null;
    const sp = id ? spans.find((x) => x.id === id) : undefined;
    if (sp) scrollChat((s, h) => scrollBy(s, scrollToShow(sp.start, sp.end, s.total, h, s.fromBottom) - s.fromBottom, h));
  }, [rendered]);
  // Row 1 is the header, so the chat's first row is terminal row 2; the prompt box follows the chat, the dropdown,
  // the task / subagent rows and the attachment line.
  const queueTop = 2 + bodyH + dropH + chromeLines.length + (queue.length ? 1 : 0);
  Object.assign(viewRef.current, { pin, spans, start: win.start, visLen: Math.min(bodyH, transcript.length - win.start), welcome,
    promptTop: queueTop + queue.length + (attachLine ? 1 : 0), promptRows: promptLines.length + 2, queueTop,
    subsTop: 2 + bodyH + dropH + subsAt, subsRows: chromeLines.length - subsAt });
  const toastOn = toast && toast.until > Date.now() ? toast.text : null;
  const hints: [string, string][] = footerHints({ focus, busy, queued: queue.length > 0, dashboard: modal?.type === 'picker' && !!modal.dashboard, hasSubagents: entries.some(isSub), draft: !!input })
    .map((h) => { const k = h.indexOf(':'); return [h.slice(0, k), h.slice(k + 1)]; });
  let body: React.ReactNode;
  if (modal) body = <ModalView modal={modal} width={innerW} height={bodyH} inputEmpty={!input} />;
  else if (welcome) body = <Welcome width={innerW} height={bodyH} ascii={!!ascii} notices={entries} cfg={cfg} />;
  else {
    const selSpan = focus === 'chat' && sel ? spans.find((x) => x.id === sel) : undefined;
    const textSel = selRef.current ? normalizeSel(selRef.current.anchor, selRef.current.head) : null;
    body = <ChatViewport lines={transcript} state={scrollState} width={cols} height={bodyH} mark={selSpan} sel={textSel} pin={pin} />;
  }

  const wired = wireModel(cfg.provider, cfg.model, cfg.modelVariant);
  const subTag = cfg.subagentModel?.mode === 'fixed' ? `sub ${cfg.subagentModel.model}` : cfg.subagentModel?.mode === 'options' ? `sub ${cfg.subagentModel.options?.length ?? 0} options` : '';
  const subEff = cfg.subagentEffort?.mode === 'fixed' ? `sub effort ${cfg.subagentEffort.effort}` : cfg.subagentEffort?.mode === 'options' ? 'sub effort options' : '';
  // B37: no banner on top; the footer's mode names the flag that turned always-approve on (until the mode changes).
  const modeText = `${mode.label.toLowerCase()}${cfg.mode === 'always-approve' && yoloFlag && cfg.mode === initialCfg.mode ? ` (${yoloFlag})` : ''}`;
  // The effort actually sent (OpenRouter's levels for this model), not the one asked for.
  const sentEff = harness.current?.sentEffort() ?? '';
  const stateSeg: Seg = phase === 'starting' ? { t: `${spinner(tick)} starting`, c: C.magenta } : phase === 'error' ? { t: '✗ backend error', c: C.red } : phase === 'setup' ? { t: '◌ needs an OpenRouter key · /keys', c: C.yellow } : busy ? { t: `${spinner(tick)} working · ctrl+x to stop`, c: C.magenta } : { t: '● ready', c: C.green };
  const footState: Seg[] = [...(queue.length ? [{ t: `${queue.length} queued`, c: C.yellow }] : []), ...(phase !== 'ready' ? [stateSeg] : [])];
  const firstPrompt = (entries.find((e) => e.kind === 'user') as { text?: string } | undefined)?.text?.split('\n')[0];

  if (modal?.type === 'picker' && modal.dashboard && screenMode === 'fullscreen') {
    return (
      <Box flexDirection="column" width={cols} height={frameH} overflow="hidden">
        <DashboardScreen width={cols} height={frameH} sessions={dashSessions.current} index={Math.min(modal.index, dashSessions.current.length)} from={Math.max(0, Math.min(modal.index, dashSessions.current.length) - dashWindow(frameH))} branch={branch} cwd={tildify(cwd)} model={wireModel(cfg.provider, cfg.model, cfg.modelVariant)} mode={mode.label.toLowerCase()} draft={input} cursor={cursor} commands={input.startsWith('/') ? COMMANDS.filter((c) => c.name.startsWith(input.split(' ')[0] ?? input)).slice(0, 6) : []} />
      </Box>
    );
  }

  return (
    <Box flexDirection="column" width={cols} height={frameH} overflow="hidden">
      {/* header/footer never fill the last column: a full-width row leaves the cursor pending-wrap and Ink's erase misses a row */}
      <SegLine line={headerLine({ title: firstPrompt && firstPrompt.length > 48 ? firstPrompt.slice(0, 47) + '…' : firstPrompt, branch, cwd: tildify(cwd), used: usage?.used, size: usage?.size, width: cols - 1 })} width={cols} />
      {body}
      <MenuSlot width={cols} rows={dropOpen ? (effortDrop.length ? effortDrop.slice(0, 8).map((e, i) => `${i === dropIdx % effortDrop.length ? '❯ ' : '  '}${effortLabel(e)}`) : modelDrop.length ? modelDrop.slice(modelFrom, modelFrom + 8).map((hit, i) => `${modelFrom + i === modelAt ? '❯ ' : '  '}${providerLabel(hit.provider).padEnd(16)}${hit.id}`) : dropdown.slice(dropFrom, dropFrom + 8).map((c, i) => `${dropFrom + i === dropAt ? '❯ ' : '  '}${c.name.padEnd(CMD_W)}${c.desc}`)) : []} />
      {chromeLines.map((l, i) => <Box key={`c${i}`} paddingLeft={1}><SegLine line={l} width={innerW} /></Box>)}
      {queue.length ? <Text color={C.yellow}>  {queue.length} queued · sends when this reply finishes · ctrl+o sends now</Text> : null}
      {queue.map((q, i) => <Text key={`q${i}`} wrap="truncate-end" color={i === qIndex ? C.teal : C.dark5}>{(i === qIndex ? '❯ ' : '  ') + q.text.replace(/\n/g, ' ⏎ ').slice(0, 70)}{i === qIndex ? '   enter sends now · e edit · x remove' : ''}</Text>)}
      {attachLine ? <SegLine line={attachLine} width={cols} /> : null}
      {/* Prompt box: the model, effort and mode sit in the bottom border; the line below has the key hints. */}
      <Box flexDirection="column" flexShrink={0} height={promptLines.length + 2}>
        {promptBox(promptLines, cols, busy || modal || focus === 'chat' ? C.promptBorder : C.promptBorderActive, statusSegs({ provider: providerLabel(cfg.provider), model: cfg.model + (wired !== cfg.model ? wired.slice(cfg.model.length) : ''), effort: cfg.effort ? effortLabel(cfg.effort) : (reasoningFor(cfg.provider, cfg.model, cfg).levels.length ? 'default' : sentEff || undefined), extra: [subTag, subEff].filter(Boolean), mode: modeText, modeColor: MODE_COLOR[mode.id] })).map((l, i) => <SegLine key={i} line={l} width={cols} />)}
      </Box>
      {toastOn ? <SegLine width={cols} line={[{ t: ' ' + toastOn, c: C.yellow }]} /> : <SegLine width={cols} line={footerLine({ hints, state: footState, width: cols - 1 })} />}
    </Box>
  );
}

function toolText(content: unknown): string {
  if (!Array.isArray(content)) return '';
  const parts: string[] = [];
  for (const c of content as any[]) {
    if (c?.type === 'content' && c.content?.type === 'text') parts.push(String(c.content.text));
    else if (c?.type === 'diff') {
      const oldL = String(c.oldText ?? '').split('\n'), newL = String(c.newText ?? '').split('\n');
      parts.push(`${c.path}`);
      for (const l of oldL.filter((x) => !newL.includes(x)).slice(0, 20)) parts.push('-' + l);
      for (const l of newL.filter((x) => !oldL.includes(x)).slice(0, 20)) parts.push('+' + l);
    } else if (c?.type === 'terminal') parts.push(`[terminal ${c.terminalId}]`);
  }
  return parts.join('\n');
}

export function providerLabel(p: ProviderId): string {
  if (p === 'openrouter') return 'OpenRouter';
  if (p === 'custom') return 'Custom (OpenAI-compatible)';
  return preset(p)?.label ?? p;
}

/** Every wrapped row of the prompt (the box shows a window of them). `sel` is a selected range [from, to). */
function promptRender(input: string, cursor: number, w: number, dim: boolean, sel?: [number, number]): Line[] {
  const glyph: Seg = { t: '❯ ', c: dim ? C.dark3 : C.teal, b: true };
  if (!input) return [[glyph, { t: ' ', bg: dim ? undefined : C.fgDark }]];
  const before = input.slice(0, cursor), at = input.slice(cursor, cursor + 1) || ' ', after = input.slice(cursor + 1);
  const segs: Seg[] = sel && sel[1] > sel[0]
    ? [{ t: input.slice(0, sel[0]), c: C.fg }, { t: input.slice(sel[0], sel[1]), c: C.bg, bg: C.teal }, { t: input.slice(sel[1]), c: C.fg }]
    : [{ t: before, c: C.fg }, { t: at === '\n' ? ' ' : at, c: C.bg, bg: dim ? undefined : C.fgDark }, { t: at === '\n' ? '\n' + after : after, c: C.fg }];
  // Split on explicit newlines, then wrap each visual line.
  const out: Line[] = [];
  let curSegs: Seg[] = [];
  const flush = () => { out.push(...wrap(curSegs, w, out.length ? [{ t: '  ' }] : [glyph], [{ t: '  ' }])); curSegs = []; };
  for (const s of segs) {
    const parts = s.t.split('\n');
    parts.forEach((p, i) => { if (i > 0) flush(); if (p) curSegs.push({ ...s, t: p }); });
  }
  flush();
  return out;
}

const FOOTER_HINTS: [string, string][] = [['Shift+Tab', 'mode'], ['Ctrl+E', 'expand'], ['Esc', 'stop'], ['/', 'commands'], ['PgUp/PgDn', 'scroll']];

/** Transcript geometry for the input layer (click/Enter → block toggle). Updated every render. */
export const transcriptRef: { current: { spans: Span[]; length: number; bodyH: number; scroll: number; /** First transcript row in the viewport. */ start: number; toggle: (id: string) => void; setSubsOpen: (f: (o: boolean) => boolean) => void } | null } = { current: null };

const TIP_PARTS = ['Shift+Tab cycles ask → plan → auto → always-approve', '! runs a shell command', 'Ctrl+C stops a turn', 'Ctrl+. lists shortcuts', 'wheel / PgUp / PgDn scroll the chat', 'end a line with \\ for a newline'];

function Welcome({ width, height, ascii, notices, cfg }: { width: number; height: number; ascii: boolean; notices: Entry[]; cfg: BsConfig }) {
  const logo = ascii ? LOGO_ASCII : LOGO;
  const boxW = Math.min(width, 90);
  const side = boxW >= 60;
  // The home menu: each action with the key that runs it.
  const menu: [string, string][] = [
    ['New session', 'ctrl+n'],
    ['Resume session', 'ctrl+r'],
    ['Changelog', '/changelog'],
    ['Quit', 'ctrl+q'],
  ];
  const tips = notices.filter((n) => n.kind === 'notice') as Extract<Entry, { kind: 'notice' }>[];
  const tipLines = cfg.showTips === false ? [] : flowTips(TIP_PARTS, boxW - 4);
  const heroH = (side ? Math.max(logo.length, 9) : logo.length + 9) + 2;
  const topPad = Math.max(0, Math.floor((height - heroH - 1 - tipLines.length - tips.length) / 3));
  return (
    <Box flexDirection="column" height={height} alignItems="center">
      {topPad > 0 ? <Box height={topPad} /> : null}
      <Box borderStyle="round" borderColor={C.gutter} width={boxW} paddingX={2} flexDirection={side ? 'row' : 'column'}>
        <Box flexDirection="column" marginRight={side ? 4 : 0} justifyContent="center">
          {logo.map((l, i) => <Text key={i} color={i < 3 ? C.teal : C.blue1}>{l}</Text>)}
        </Box>
        <Box flexDirection="column" flexGrow={1}>
          <Text><Text color={C.fg} bold>{NAME}</Text><Text color={C.dark5}>  {VERSION}</Text></Text>

          <Text color={C.dark5} wrap="truncate-end">{providerLabel(cfg.provider)} · {cfg.model}</Text>
          <Text> </Text>
          {menu.map(([k, v]) => (
            <Text key={k} wrap="truncate-end"><Text color={C.fg}>{k.padEnd(18)}</Text><Text color={C.dark5}>{v}</Text></Text>
          ))}
        </Box>
      </Box>
      <Box marginTop={1} width={boxW} flexDirection="column">
        {tipLines.map((l, i) => <Text key={i} color={C.dark5}><Text color={C.teal}>{i === 0 ? 'tip ' : '    '}</Text>{l}</Text>)}
      </Box>
      {tips.map((t, i) => (
        <Box key={i} width={boxW}><Text color={t.level === 'error' ? C.red : t.level === 'warn' ? C.yellow : C.dark5} wrap="wrap">{(t.level === 'info' ? '· ' : '! ') + t.text}</Text></Box>
      ))}
    </Box>
  );
}

function ModalView({ modal, width, height, inputEmpty = true }: { modal: Modal; width: number; height: number; inputEmpty?: boolean }) {
  const boxW = Math.min(width, 100);
  if (modal.type === 'permission') {
    const a = modal.ask;
    return (
      <Box flexDirection="column" height={height} justifyContent="flex-end">
        <Box borderStyle="round" borderColor={C.yellow} flexDirection="column" paddingX={1} width={boxW}>
          <Text color={C.yellow} bold>Permission requested<Text color={C.fgDark} bold={false}> · from {a.source ?? 'main agent'}{modal.waiting ? ` · ${modal.waiting} more waiting` : ''}</Text></Text>
          <Text color={C.fg} wrap="truncate-end">{a.kind ? `[${a.kind}] ` : ''}{a.title}</Text>
          {a.detail ? <Text color={C.comment} wrap="truncate-end">{a.detail.slice(0, (boxW - 4) * 3)}</Text> : null}
          <Text> </Text>
          {modal.confirm ? (() => { const c = modal.confirm; const o = a.options.find((x) => x.optionId === c.optionId); return (<>
            <Text color={C.yellow} bold wrap="truncate-end">Allow always for this session? y/N<Text color={C.fgDark} bold={false}>{o?.name ? ` · ${o.name}` : ''}</Text></Text>
            <Text color={!c.yes ? C.teal : C.fgDark} bold={!c.yes}>{!c.yes ? '❯ ' : '  '}No, go back<Text color={C.dark3}>  (n)</Text></Text>
            <Text color={c.yes ? C.teal : C.fgDark} bold={c.yes}>{c.yes ? '❯ ' : '  '}Yes, allow always for this session<Text color={C.dark3}>  (y)</Text></Text>
            {modal.note ? <Text color={C.yellow} wrap="truncate-end">{modal.note}</Text> : null}
            <Text color={C.dark3} wrap="truncate-end">{permFooter({ confirm: true, typed: false, inputEmpty })}</Text>
          </>); })() : (<>
          {a.options.map((o, i) => (
            <Text key={o.optionId} color={i === modal.index ? C.teal : C.fgDark} bold={i === modal.index}>{i === modal.index ? '❯ ' : '  '}{o.name}<Text color={C.dark3}>{o.kind === 'allow_once' ? '  (y)' : o.kind === 'allow_always' ? '  (a)' : o.kind.startsWith('reject') ? '  (n)' : ''}</Text></Text>
          ))}
          {modal.note ? <Text color={C.yellow} wrap="truncate-end">{modal.note}</Text> : null}
          <Text color={C.dark3} wrap="truncate-end">{permFooter({ confirm: false, typed: !!modal.typed, inputEmpty })}</Text>
          </>)}
        </Box>
      </Box>
    );
  }
  if (modal.type === 'picker') {
    const maxItems = Math.min(12, Math.max(5, height - 8));
    const start = Math.max(0, Math.min(modal.index - Math.floor(maxItems / 2), Math.max(0, modal.items.length - maxItems)));
    const shown = modal.items.slice(start, start + maxItems);
    const above = start;
    const below = Math.max(0, modal.items.length - (start + shown.length));
    const bodyLines = modal.body ? modal.body.trim().split('\n') : [];
    const bodyMax = Math.max(3, height - modal.items.length - 8);
    const bodyShown = bodyLines.length > bodyMax ? [...bodyLines.slice(0, bodyMax - 1), `… ${bodyLines.length - bodyMax + 1} more lines (the full plan is in the transcript)`] : bodyLines;
    return (
      <Box flexDirection="column" height={height} justifyContent="flex-end">
        <Box borderStyle="round" borderColor={C.promptBorderActive} flexDirection="column" paddingX={1} width={boxW}>
          {bodyShown.length ? (
            <Box flexDirection="column" marginBottom={1}>
              {bodyShown.map((l, i) => <Text key={i} color={/^#/.test(l) ? C.fg : C.fgDark} bold={/^#/.test(l)} wrap="wrap">{l || ' '}</Text>)}
            </Box>
          ) : null}
          <Text color={C.teal} bold wrap="wrap">{modal.title}</Text>
          {shown.map((it, k) => {
            const i = start + k;
            if (it.group) return <Text key={it.value + i} color={C.teal} wrap="truncate-end">{it.label}</Text>;
            const sel = i === modal.index;
            return (
              <Text key={it.value + i} wrap="truncate-end">
                <Text color={sel ? C.teal : it.color ?? C.fgDark} bold={sel}>{(sel ? '❯ ' : '  ') + it.label.slice(0, 36).padEnd(38)}</Text>
                <Text color={C.comment}>{it.hint ?? ''}</Text>
              </Text>
            );
          })}
          <Text color={C.dark3}>{above ? `↑ ${above} more · ` : ''}{below ? `↓ ${below} more · ` : ''}↑↓ PgUp PgDn · Enter · Esc {modal.onCancel ? 'no' : 'close'}</Text>
        </Box>
      </Box>
    );
  }
  if (modal.type === 'input') {
    const shown = modal.secret ? '•'.repeat(Math.min(modal.value.length, 48)) : modal.value;
    return (
      <Box flexDirection="column" height={height} justifyContent="flex-end">
        <Box borderStyle="round" borderColor={C.teal} flexDirection="column" paddingX={1} width={boxW}>
          <Text color={C.teal} bold>{modal.title}</Text>
          {modal.body ? modal.body.map((l, i) => <Text key={i} color={C.fgDark} wrap="wrap">{l}</Text>) : null}
          {modal.body ? <Text> </Text> : null}
          <Text><Text color={C.teal}>› </Text><Text color={C.fg}>{shown}</Text><Text backgroundColor={C.fgDark}> </Text></Text>
          {modal.error ? <Text color={C.red} wrap="wrap">{modal.error}</Text> : null}
          <Text color={modal.busy ? C.magenta : C.dark3} wrap="truncate-end">{modal.hint}</Text>
          {modal.busy ? null : <Text color={C.dark3}>Enter submit · Esc cancel</Text>}
        </Box>
      </Box>
    );
  }
  // Rows like "  /name      description": wrap the description under itself (hanging indent), not at column 0.
  const lines = modal.lines.flatMap((l) => (l.length > 1 && /^ {2}\S.*\s$/.test(l[0].t) && l[0].t.length < (boxW - 4) / 2 ? wrap(l.slice(1), boxW - 4, [l[0]]) : wrap(l, boxW - 4)));
  const shown = lines.slice(modal.offset, modal.offset + Math.max(3, height - 4));
  return (
    <Box flexDirection="column" height={height}>
      <Box borderStyle="round" borderColor={C.gutter} flexDirection="column" paddingX={1} width={boxW} height={Math.min(height, shown.length + 4)}>
        <Text color={C.teal} bold>{modal.title}</Text>
        {shown.map((l, i) => <SegLine key={i} line={l} width={boxW} />)}
        <Text color={C.dark3}>{lines.length > shown.length ? '↑↓ PgUp PgDn scroll · ' : ''}Esc close</Text>
      </Box>
    </Box>
  );
}

/** The Ctrl+. overlay, read from the one keymap table. */
export function shortcutsLines(mouseOn: boolean): Line[] {
  const w = Math.max(...KEYMAP.map((b) => b.keys.length)) + 3;
  const L: Line[] = [];
  let group = '';
  for (const b of KEYMAP) {
    if (b.group !== group) { if (group) L.push([]); group = b.group; L.push([{ t: group, c: C.teal, b: true }]); }
    L.push([{ t: '  ' + b.keys.padEnd(w), c: C.cyan }, { t: b.action, c: C.fgDark }]);
  }
  L.push([], [{ t: mouseOn ? 'Mouse capture is on. /mouse off hands the mouse back to the terminal.' : 'Mouse capture is off (inline mode, --no-mouse, BS_NO_MOUSE or /mouse off).', c: C.comment }]);
  return L;
}

function helpLines(): Line[] {
  const L: Line[] = [[{ t: 'Commands', c: C.teal, b: true }]];
  for (const c of COMMANDS) L.push([{ t: '  ' + c.name.padEnd(CMD_W), c: C.yellow }, { t: c.desc, c: C.fgDark }]);
  L.push([], [{ t: 'Keys', c: C.teal, b: true }]);
  const keys: [string, string][] = [
    ['Enter', 'send (queued while the agent works; Enter again sends the queued one)'], ['Ctrl+O', 'send now'], ['\\ + Enter', 'newline'], ['Shift+Tab', 'cycle mode ask → plan → auto → always-approve'],
    ['Ctrl+N', 'new session'], ['Ctrl+R', 'resume a session'], ['Ctrl+P', 'command palette'], ['F2', 'settings'],
    ['Esc', 'close a menu; Esc Esc clears the prompt (never stops a turn)'], ['Ctrl+C', 'clear the prompt, else stop the turn; twice on empty input to quit'], ['Ctrl+X', 'stop the running turn'], ['Ctrl+D', 'quit'],
    ['Ctrl+E', 'show/hide thinking'], ['Ctrl+T', 'show the plan (todo list)'], ['!cmd', 'run a shell command yourself (empty prompt + !)'], ['Ctrl+V', 'attach a clipboard image'], ['@file.png', 'attach an image (or paste/drop its path)'], ['PgUp/PgDn, wheel', 'scroll the chat'], ['Home/End', 'first / latest message (empty prompt; Ctrl+Home/End anytime)'], ['↑/↓', 'move in the prompt, then prompt history'], ['Tab', 'complete a slash command, else focus the chat (↑↓ select, Enter opens)'], ['Ctrl+.', 'all shortcuts (/shortcuts)'], ['Ctrl+\\', 'dashboard (/dashboard)'],
  ];
  for (const [k, v] of keys) L.push([{ t: '  ' + k.padEnd(Math.max(12, ...keys.map(([x]) => x.length + 2))), c: C.cyan }, { t: v, c: C.fgDark }]);
  L.push([], [{ t: 'Modes', c: C.teal, b: true }]);
  for (const m of MODES) L.push([{ t: '  ' + m.id.padEnd(16), c: MODE_COLOR[m.id] }, { t: `${m.harnessPreset.padEnd(19)} ${m.blurb}`, c: C.fgDark }]);
  return L;
}

function skillLines(cwd: string, agentsSkills: boolean): Line[] {
  const skills = listSkills(cwd, agentsSkills);
  const L: Line[] = [[{ t: `${skills.length} skills. The agent loads one with its skill tool when a task matches.`, c: C.comment }], []];
  for (const s of skills) {
    L.push([{ t: s.name, c: C.yellow, b: true }, { t: `  (${s.source})`, c: C.dark3 }]);
    L.push([{ t: '  ' + s.description.slice(0, 300), c: C.fgDark }]);
  }
  L.push([], [{ t: `Add your own: ${tildify(paths.userSkills)}/<name>/SKILL.md or <project>/.bs/skills/<name>/SKILL.md`, c: C.comment }]);
  L.push([{ t: agentsSkills ? 'Shared ~/.agents/skills folders: loaded (agentsSkills on).' : 'Shared ~/.agents/skills folders: not loaded. Opt in with --agents-skills or `' + COMMAND + ' config set agentsSkills true`.', c: C.comment }]);
  return L;
}

/** Home / End in their xterm, rxvt, VT and modified (ESC[1;<mod>H) spellings; `mod` = Ctrl or Shift held. */
export function homeEndKey(d: string): { which: 'home' | 'end'; mod: boolean } | null {
  const m = /^\x1b(?:\[(?:1;(\d))?([HF])|O([HF])|\[([1478])(?:;(\d))?[~$^])$/.exec(d);
  if (!m) return null;
  const letter = m[2] ?? m[3];
  const which = letter ? (letter === 'H' ? 'home' : 'end') : (m[4] === '1' || m[4] === '7' ? 'home' : 'end');
  const modN = Number(m[1] ?? m[5] ?? 1);
  return { which, mod: modN > 1 || /[$^]$/.test(d) };
}
