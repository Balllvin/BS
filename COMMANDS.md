# BS Command & Settings Reference

Complete reference for `bscode` CLI subcommands, flags, TUI slash commands,
keybindings, configuration keys, and environment variables.

## Permission Modes & Sandbox Profiles

| Mode (`--permission-mode`) | Sandbox level | Approvals |
| --- | --- | --- |
| `plan` | `read-only` | Edits and commands rejected; writes a plan only |
| `ask` (`default`) | `workspace-write` | Prompts (`y` once, `a` always, `n` no) before edits, commands, network, and escalation; headless declines and exits `3` |
| `auto` (`acceptEdits`, `agent`) | `workspace-write` | In-sandbox tools run; network and escalation still ask |
| `dont-ask` (`dontAsk`) | `workspace-write` | Anything that would ask is declined |
| `always-approve` (`bypassPermissions`) | `danger-full-access` | Unsandboxed, no approvals |

`Shift+Tab` cycles `ask` → `plan` → `auto` → `always-approve`. `dont-ask` is
outside the ring and can be selected with `/dont-ask`, `/mode dont-ask`,
`--permission-mode dont-ask`, or `bscode config set permission_mode dont-ask`.
Leaving `plan` mode or entering `always-approve` in the TUI always asks for
confirmation first with No preselected.

In an approval dialog, typing goes into the prompt box and `Enter` queues it.
Only a single `y`/`a`/`n` with no follow-up key within `approval_key_window_ms`
(default `250` ms), `Enter` with nothing typed, or `Esc` answers the dialog.
Pressing `a` prompts `Allow always for this session? y/N` (armed after `600` ms).

| Sandbox (`--sandbox`, `BS_SANDBOX`) | Meaning |
| --- | --- |
| (unset) / `default` | Follow the active permission mode |
| `workspace` (`workspace-write`) | Writes allowed only inside project and temp; network blocked |
| `read-only` | No file writes; network blocked |
| `strict` | Read-only; network and web tools cannot be approved |
| `off` (`danger-full-access`, `full-access`) | No sandbox |

`sandbox_mode` accepts `enforce` (follow mode) or `off`; other values are
rejected.

## CLI Subcommands

| Command | Description |
| --- | --- |
| `bscode [prompt]` | Launch fullscreen TUI (optionally with an initial prompt) |
| `bscode -p "<prompt>"` | Headless run: execute once, print output, and exit |
| `bscode login [provider] [--import-env] [--status]` | Save an API key (OpenRouter by default) or check key status |
| `bscode logout [provider \| --all]` | Remove stored API key(s) |
| `bscode config show\|get\|set\|unset\|path [--project]` | Inspect or edit `~/.bs/config.json` (or `<repo>/.bs/config.json` with `--project`) |
| `bscode providers list\|add\|detect\|use\|vision\|reasoning\|remove` | Manage OpenAI-compatible, local, and SSH-tunneled (`--ssh-tunnel <host:port>`) providers |
| `bscode harness list\|doctor\|use\|lora\|init\|test\|add\|remove` | List, probe, pin (`--project`), assign per-harness LoRA adapters, scaffold, smoke-test, or define agent harnesses (`native`, `pi`, `oppi`, `omp`, `codex`, `bs-jsonl`, custom) |
| `bscode peers list\|add\|remove\|status\|import\|sync` | Manage remote SSH peers for tunneled inference, provider/key import, and session sync |
| `bscode sync [peer] [--pull\|--push] [--cwd] [--all] [--dry-run]` | Sync DSH/BS sessions with configured peers (alias for `peers sync`) |
| `bscode models [--live] [--vision] [--check]` | List curated models, live OpenRouter free models, or verify built-in IDs |
| `bscode sessions list\|search\|delete\|rename\|show` | Manage saved sessions (`list` supports `-n`, `--all`, `--json`) |
| `bscode export <session> [file] [-o file] [-c] [--json]` | Export a session as Markdown or JSON |
| `bscode usage [session] [turn] [--json]` | Show token usage per turn |
| `bscode inspect [--json]` | Show effective mode, sandbox, hidden paths, MCP servers, and skills for cwd |
| `bscode doctor [--json]` | Verify native binary, lazy TLS/zstd libraries, keys, sandbox, and MCP servers |
| `bscode mcp list\|add\|remove\|enable\|disable\|doctor` | Manage MCP servers (`-t`, `-s`, `-e`, `-H` options) |
| `bscode worktree create\|list\|show\|rm\|gc` | Manage git worktrees (`gc` aliases `prune`, `--dry-run`, `--max-age`, `-f`) |
| `bscode update [--check] [--json] [--version X] [--force] [--alpha\|--stable] [--verify]` | Check, install, or verify updates from GitHub releases |
| `bscode du [--json]` | Report disk usage under `~/.bs` |
| `bscode completions bash\|zsh\|fish` | Print shell completion script |
| `bscode version [--json] [--credits]` | Print version (`-v`, `--version`) or credits |

Hidden compatibility aliases (still accepted, omitted from `--help` and
completions): `keys`, `credits`, `about`, `skills`, `provider`.

### Peers, SSH Tunnels & Session Sync

- `bscode peers list [--json]` — list configured remote peers
- `bscode peers add <name> [--ssh <host>] [--fallback <host>] [--auto-sync] [--import] [--api] [--with-key]` — save an SSH peer (optionally probing and importing its local/API providers and keys)
- `bscode peers remove <name>` (alias `rm`) — remove a configured peer
- `bscode peers status [name] [--json]` — probe peer reachability, SSH target, latency, and live model servers
- `bscode peers import <name> [--local] [--api] [--with-key] [--force]` — import tunneled local servers, API providers, and keys from a peer
- `bscode peers sync [peer] [--pull|--push] [--cwd] [--all] [--since <days>] [--include-tmp] [--dry-run] [--json]` (or `bscode sync ...`) — sync DSH/BS session logs and titles with peers, rewriting cross-OS `cwd` headers automatically
- `bscode peers daemon install|pair|status [peer] [--port 7473]` — install `peerd` (`systemd --user` on Linux / `launchd` on macOS) and pair pinned-TLS credentials for millisecond LAN inference and sync (with automatic multiplexed SSH fallback)
- `bscode peerd [--bind 0.0.0.0:7473]` — run the resident pinned-TLS 1.3 peer daemon directly
- `bscode providers add <name> --ssh-tunnel <host:port> [--models a,b]` (also accepts `host:remoteHost:port`) — forward a remote peer's local model server (via `peerd` pinned-TLS proxy when paired, or SSH tunnel fallback)

## Top-Level Flags

| Flag | Description |
| --- | --- |
| `-p`, `--print`, `--single` | Run headless and exit |
| `--prompt-file <file>` | Read prompt from file |
| `--output-format plain\|json\|streaming-json` | Headless output format |
| `--allow-declines` | Exit `0` even if a tool call was declined (default exit `3`) |
| `-m`, `--model <[provider:]model>` | Select model (and optionally provider) |
| `--provider <name>` | Select configured provider |
| `--reasoning-effort`, `--effort <level>` | `default\|off\|minimal\|low\|medium\|high\|xhigh\|max` |
| `--variant nitro\|floor\|exacto\|off` | OpenRouter routing variant for non-`:free` models |
| `--reasoning`, `--reasoning-display <mode>` | Reasoning placement: `collapsed\|expanded\|status\|drawer\|hidden` |
| `--harness <name>` | Select agent harness (`native`, `pi`, `oppi`, `omp`, `codex`, or custom) |
| `--lora <adapter>` | Override active harness LoRA adapter for this run (`none`/`off` forces base model, `inherit` clears override) |
| `--harness-mode ptc\|ptc-only\|standard` | Execution mode (`ptc` default with fork delegation, `ptc-only`, or `standard`) |
| `--team on\|off` | Enable or disable agent teamwork for new sessions (default `on`) |
| `--permission-mode <mode>` | `plan`, `ask` (`default`), `auto` (`acceptEdits`), `dont-ask`, `always-approve` (`bypassPermissions`) |
| `--always-approve`, `--yolo`, `--dangerously-skip-permissions`, `--permission-mode always-approve` | Unsandboxed, no approvals |
| `--sandbox workspace\|read-only\|strict\|off` | Override sandbox profile |
| `--tool-network` | Allow network access for shell commands in this run |
| `--allow <rule>`, `--deny <rule>` | Tool rules, e.g. `"Bash(git status)"`, `"Bash(npm:*)"`, `"Write"` (repeatable) |
| `--tools <a,b>`, `--disallowed-tools <a,b>` | Restrict enabled tools |
| `--rules <text>`, `--append-system-prompt <text>` | Append extra instructions to the system prompt |
| `-r`, `--resume [id\|text]` | Resume latest session or match by ID, title, or message text |
| `-c`, `--continue` | Resume latest session in current directory |
| `-w`, `--worktree[=name]` | Start in a new git worktree (`--worktree-ref <ref>` to branch from) |
| `--cwd <dir>`, `-C <dir>` | Set workspace directory |
| `-i`, `--image <path>` | Attach an image (repeatable) |
| `--agents-skills` | Also load `~/.agents/skills` and `<project>/.agents/skills` |
| `--no-plan` | Disable plan mode for this run |
| `--disable-web-search` | Disable OpenRouter `web_search` / `web_fetch` tools |
| `--no-alt-screen` | Render inline without alternate screen buffer |
| `--no-mouse` | Disable mouse reporting |
| `--no-auto-update` | Skip update check for this run |
| `-v`, `--version`, `-h`, `--help` | Show version or help |

Headless JSON errors carry structured `code` values (`PAYMENT_REQUIRED`,
`RATE_LIMITED`, `DAILY_FREE_LIMIT`, `AUTH_FAILED`, `MODEL_NOT_FOUND`,
`PROVIDER_ERROR`, `MODEL_ERROR`, `ALL_MODELS_FAILED`, `MAX_STEPS`,
`REPEATED_TOOL_CALL`, `INTERRUPTED`, `NO_IMAGE_INPUT`).

## TUI Slash Commands

- `/help` (`/?`) — show commands and shortcuts
- `/plan [task]` — switch to plan mode (or start planning a task)
- `/ask` (alias `/default`, `/normal`) — switch to ask mode
- `/auto` — toggle auto mode
- `/dont-ask` (alias `/dontask`) — switch to dont-ask mode
- `/always-approve` (alias `/yolo`) — toggle always-approve (with confirmation)
- `/mode [name]` — pick or set permission mode
- `/model` (`-m`, `/m`, `/models`) `[provider:model] [--session]` — pick or set model
- `/provider` (alias `/providers`) — switch or add a provider
- `/harness [name|list|doctor] [--session|--project|--user]` (alias `/harnesses`) — open harness picker (clickable from the top status bar), probe status, or switch/pin harness
- `/lora [adapter|none|inherit] [--session|--project|--user]` (alias `/adapter`) - open searchable per-harness LoRA picker or set adapter override
- `/effort [level] [--session]` — set reasoning effort for the active model
- `/variant [nitro|floor|exacto|off] [--project]` — set OpenRouter routing variant
- `/fallback [a,b|none|default] [--project]` — configure fallback chain
- `/subagents [inherit|<model>|options ...] [--project|--session]` — configure subagent models
- `/subagent-effort [inherit|<level>|options ...] [--project|--session]` — configure subagent reasoning effort
- `/subagent-view` (shortcut `Ctrl+G`) — open full-screen subagent viewer (`[ <- Back ]`, `[ < Prev ]`/`[ Next > ]`)
- `/max-agents [<n>|off] [--project|--session]` (aliases `/maxagents`, `/concurrency`, `/parallel`) — cap total live agents
- `/resume` — resume a saved session
- `/new` (aliases `/clear`, `/home`, `/welcome`) — start a fresh session
- `/compact` — summarize conversation to free context
- `/context` — show context usage, sandbox, and network state
- `/copy [N] [file]` — copy an assistant response (or write to file)
- `/export [file]` — export transcript as Markdown
- `/history` — show prompts sent in this session
- `/recap` (alias `/summarize`) — ask the agent to summarize the session
- `/rename <title>` (alias `/title`) — rename current session
- `/delete` — delete current session and start fresh
- `/session-info` (alias `/info`) — show session ID, log path, model, mode, and usage
- `/usage` (alias `/cost`) — show token usage per turn
- `/view-plan` (aliases `/show-plan`, `/plan-view`) — view current plan
- `/settings` (aliases `/config`, `/preferences`, `/prefs`) — open settings modal
- `/login` / `/logout` — set or clear stored API key
- `/mcps` (alias `/mcp`) — inspect configured MCP servers
- `/peers [name]` — list and probe configured remote peers (reachability, latency, target, and live model servers)
- `/sync [peer] [--pull|--push] [--cwd] [--dry-run]` — sync DSH/BS sessions with configured peers
- `/doctor` — check sandbox, network, and key status
- `/release-notes` (alias `/changelog`) — view release notes
- `/image <path|paste|clear>` (alias `/img`) — attach or clear images
- `/skills` — list bundled, user, and project skills
- `/transcript` (alias `/log`) — open full conversation viewer
- `/find <text>` — search the transcript (also available to the model/subagents/`run_code` via the built-in `chat_search` tool across active, unsaved, and prior sessions)
- `/bg` (aliases `/jobs`, `/bg-jobs`) — inspect running or finished background commands and timers
- `/reasoning [collapsed|expanded|status|drawer|hidden|inherit] [--session|--project|--user]` (aliases `/think-place`, `/thinking-display`): set where reasoning displays (precedence: session override, harness `ui.reasoning`, config `reasoningDisplay`)
- `/thinking` — toggle thinking block expansion (`Ctrl+E`)
- `/queue [send|edit <N>|cancel <N>|clear]` — inspect, edit, cancel, clear, or manually resume queued prompts
- `/privacy` — show data egress and storage summary
- `/docs [readme|commands|harnesses|security|changelog|credits]` — view bundled documentation
- `/tutorial` — show quick tips
- `/shortcuts` (aliases `/keybindings`, `/keys-help`) — open shortcuts overlay
- `/dashboard` (alias `/agents-dashboard`) — open session & subagent dashboard
- `/fullscreen` / `/minimal` — switch agent list layout
- `/rewind` — start a fresh chat while keeping the saved log
- `/mouse [on|off]` — toggle fullscreen mouse reporting
- `/quit` (aliases `/exit`, `/q`) — exit `bscode`

## Settings (`bscode config`)

Use `bscode config show` to list every key, `bscode config get|set|unset <key>`,
or `--project` to write project-scoped overrides to `.bs/config.json`.

| Key | Description |
| --- | --- |
| `permission_mode` | `plan`, `ask`, `auto`, `dont-ask`, `always-approve` |
| `sandbox` | `default`, `workspace`, `read-only`, `strict`, `off` |
| `sandbox_mode` | `enforce` or `off` |
| `tool_network` | Allow shell network access (`true`/`false`) |
| `remember_tool_approvals` | Offer "always allow" in approval prompts (default `true`) |
| `default_selected_permission` | Preselected choice in approval dialogs (`allow`\|`deny`) |
| `approval_key_window_ms` | Single-key `y`/`a`/`n` hold window in ms (default `250`) |
| `plan_mode` | Enable plan mode (`true`/`false`) |
| `provider` | Active provider (`openrouter` or configured BYO name) |
| `harness` | Active agent harness (`native`, `pi`, `oppi`, `omp`, `codex`, or custom; `--project`) |
| `default_model` | Default model ID (supports `provider:model`) |
| `reasoning_effort` | Default reasoning effort |
| `model_variant` | OpenRouter variant (`nitro`\|`floor`\|`exacto`\|`off`, `--project`) |
| `vision_model` | Fallback vision model (`provider:model`, `--project`) |
| `fallback_models` | Ordered fallback list, `none`, or `default` (`--project`) |
| `openrouter_models` | Extra OpenRouter model IDs to list |
| `web_search` | Enable OpenRouter `web_search` / `web_fetch` |
| `web_model` | OpenRouter model used to relay web tools |
| `subagent_model`, `subagent_model_options` | Subagent model routing (`--project`) |
| `subagent_effort`, `subagent_effort_options` | Subagent effort routing (`--project`) |
| `max_subagents` | Max concurrent child subagents (default `40`) |
| `max_agents` | Cap total live agents including main (`0` = off, `1` = no delegation, `--project`) |
| `max_steps` | Max tool calls per turn (default `0` = unlimited; positive values auto-extend on active recovery) |
| `max_repeat_tool_calls` | Loop guard on identical tool calls (default `5`, `0` = off) |
| `compact_threshold` | Token count (`250000` default) or context percent (`<= 100`) triggering compaction |
| `kv_cache_ttl` | Hours before expiring saved KV-cache slot files in `~/.bs/kv-cache` (default `24`, `0` = keep) |
| `agents_skills` | Load `~/.agents/skills` and `.agents/skills` (default `false`) |
| `rules` | Extra system-prompt instructions |
| `show_thinking_blocks` | Show thinking blocks in the TUI (default `true`; `false` sets `reasoning_display` to `hidden`) |
| `reasoning_display` | Where reasoning shows up: `collapsed` (default), `expanded`, `status`, `drawer`, or `hidden` (JSON key `reasoningDisplay`) |
| `show_tips` | Show tip lines under the welcome card (default `false`) |
| `auto_update` | Daily update notice (default `true`) |
| `update_channel` | `stable` or `beta` |

## Environment Variables

- `BS_HOME` — state directory (default `~/.bs`)
- `OPENROUTER_API_KEY`, `BS_OPENROUTER_API_KEY` — OpenRouter API key
- `BS_PROVIDER`, `BS_MODEL`, `BS_VISION_MODEL`, `BS_MODEL_VARIANT`, `BS_EFFORT`, `BS_HARNESS`, `BS_LORA`, `BS_REASONING_DISPLAY`
- `BS_PERMISSION_MODE`, `BS_SANDBOX`, `BS_TOOL_NETWORK`
- `BS_MAX_AGENTS`, `BS_KV_CACHE_TTL`, `BS_COMPACT_THRESHOLD`
- `BS_AGENTS_SKILLS`, `BS_NO_MOUSE`, `BS_ASCII`
- `BSCODE_NO_UPDATE_CHECK`, `BSCODE_UPDATE_CHANNEL`, `BSCODE_UPDATE_REPO`

### Harnesses

Switch between the built-in loop and external RPC coding harnesses from the CLI,
top status bar pill, `/harness`, or `~/.bs/config.json`:

- Built-ins: `native` (built-in C11 loop), `pi` (`pi-rpc`), `oppi` (`pi-rpc`,
  auto-falls back to `pi -e`), `omp` (`pi-rpc`), and `codex` (`codex-rpc`).
- Commands: `bscode harness list [--json] [--probe]`, `bscode harness doctor`,
  `bscode harness use <name> [--project]`,
  `bscode harness lora [harness] [adapter|none|clear|inherit] [--project] [--json]`,
  `bscode harness init <name> [--protocol bs-jsonl|pi-rpc|codex-rpc] [--cmd <bin>] [--lora <adapter>] [--badge <lbl>] [--color <c>] [--reasoning <mode>] [--force]`,
  `bscode harness test <name> [--json]`,
  `bscode harness add <name> --protocol bs-jsonl|pi-rpc|codex-rpc|native --cmd <bin> [--lora <adapter>] [--arg x] [--env K=V] [--desc s] [--badge <lbl>] [--color <c>] [--reasoning <mode>]`,
  `bscode harness remove <name>`.
- Drop-in plugins: `~/.bs/harnesses/<name>/harness.json` auto-discovers user
  harnesses (explicit `~/.bs/config.json` entries override plugin dirs;
  relative `./command` paths resolve inside the plugin dir; project
  `.bs/config.json` blocks `harnesses` for security, while `"harnessLoras"` is
  allowed in both user and project config). See
  [HARNESSES.md](HARNESSES.md) (or `/docs harnesses`) for the `bs-jsonl` wire
  protocol, LoRA composition rules, supported `ui.color` names, and porting
  recipes.
- TUI: click the harness pill in the top bar or run `/harness` to open the
  picker and toggle between session-only and pinned scope, or pass
  `--session`/`--project` directly.
- Custom `"harnesses"` schema in `~/.bs/config.json`:

```json
{
  "harness": "native",
  "harnesses": {
    "my-pi": {
      "protocol": "pi-rpc",
      "command": "pi",
      "args": ["--mode", "rpc"],
      "env": { "FOO": "bar" },
      "description": "Custom Pi wrapper"
    }
  }
}
```

When `bscode`'s active provider is `openrouter`, `codex` uses its own configured
default model instead of forwarding the OpenRouter model ID.
