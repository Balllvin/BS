# BS Harnesses and UI Porting Guide

BS (`bscode`) runs its built-in C11 agent loop (`native`) by default and can delegate turns to external coding agents over `stdin`/`stdout` JSONL protocols. Use drop-in plugins under `~/.bs/harnesses/<name>/` to plug in your own agent loop and render every event with `bscode`'s TUI widgets.

Open this guide inside `bscode` at any time with `/docs harnesses`.

## 30-second quickstart

Scaffold a runnable plugin, verify the handshake, and switch to it:

```sh
bscode harness init my-agent
bscode harness test my-agent
bscode --harness my-agent
```

Inside an active TUI session, switch harnesses without editing config:

```text
/harness my-agent --session
```

You can also click the harness pill in the top bar or run `/harness` with no arguments to open the searchable picker and toggle between session-only and user-pinned scope (pass `--project` for project-pinned scope).

## Built-in harnesses

| Name | Protocol | Default command | Notes |
| --- | --- | --- | --- |
| `native` | `native` | built-in | Pure C11 loop (`ptc`, `ptc-only`, and `standard` modes). |
| `pi` | `pi-rpc` | `pi --mode rpc` | `earendil-works/pi` RPC mode; bridges non-OpenRouter providers via a temp `models.json`. |
| `oppi` | `pi-rpc` | `oppi --mode rpc` | `huggingface/oppi` lean Pi extension (resolution order below). |
| `omp` | `pi-rpc` | `omp --mode rpc` | `can1357/oh-my-pi` RPC mode. |
| `codex` | `codex-rpc` | `codex app-server --listen stdio://` | `openai/codex` JSON-RPC 2.0 app-server. When `bscode`'s active provider is `openrouter`, `codex` uses its own configured default model instead of forwarding the OpenRouter model ID. |

For `oppi`, `bscode` checks executables and extensions in this order:

1. `oppi` on `PATH` (launched as `oppi --mode rpc`).
2. `pi` on `PATH` with `-e $BS_OPPI_EXT` when `BS_OPPI_EXT` is set.
3. `pi -e ~/.bs/harnesses/oppi/extension/oppi.ts` when that local file exists.
4. `pi -e git:github.com/huggingface/oppi`.

## Drop-in plugin layout

Create one directory per user plugin under `~/.bs/harnesses/<name>/` (or `$BS_HOME/harnesses/<name>/`) containing a `harness.json` manifest:

```text
~/.bs/harnesses/my-agent/
  harness.json
  run.py
```

`bscode` auto-discovers every subdirectory with a valid `harness.json`. Explicit entries under `"harnesses"` in `~/.bs/config.json` override a plugin directory with the same name. Relative commands starting with `./` (such as `"./run.py"`) resolve relative to the plugin directory.

For security, project-scoped `.bs/config.json` files block `"harnesses"`, `"providers"`, `"peers"`, `"mcpServers"`, and `"permissions"`. A repository can pin `"harness": "my-agent"` only if you already installed or configured `my-agent` on your machine.

To remove a config-defined harness, run `bscode harness remove <name>`. For a drop-in plugin directory, `bscode` refuses to delete files automatically and prints the `rm -rf ~/.bs/harnesses/<name>` path instead.

### `harness.json` reference

```json
{
  "name": "my-agent",
  "description": "Custom Python agent speaking bs-jsonl",
  "protocol": "bs-jsonl",
  "command": "./run.py",
  "args": ["--verbose"],
  "lora": "my-lora",
  "env": {
    "PYTHONUNBUFFERED": "1"
  },
  "ui": {
    "badge": "MY-AGENT",
    "color": "teal",
    "reasoning": "drawer"
  }
}
```

Field rules:

- `name`: 1 to 48 characters matching `[A-Za-z0-9._-]`.
- `description`: optional summary shown by `bscode harness list`.
- `protocol`: `bs-jsonl` (aliases `jsonl`, `plugin`), `pi-rpc`, `codex-rpc`, or `native`.
- `command`: executable name on `PATH`, absolute path, or plugin-relative `./path`.
- `args`: optional string array appended after `command`.
- `lora` (alias `adapter`): optional default LoRA adapter name or full model ID applied when running this harness (`none`/`off` forces the raw base model, `inherit` clears the override).
- `env`: optional object of string environment overrides.
- `ui.badge`: optional short label rendered in the top-bar pill (defaults to the harness name).
- `ui.color`: optional pill color. Supported names: `muted` (or `gray`/`grey`), `cyan`, `magenta` (or `purple`), `blue`, `green`, `yellow` (or `amber`), `teal`, `orange`, `red`.
- `ui.reasoning`: optional default reasoning placement for this harness (`inherit`, `collapsed`, `expanded`, `status`, `drawer`, or `hidden`).

For compact config entries, `badge`, `color`, and `reasoning` are also accepted at the top level alongside `protocol` and `command`.

## Base model and per-harness LoRA adapters

Keep one base model configured and attach a separate LoRA adapter to each harness via `harness.json` (`"lora"` or `"adapter"`), `~/.bs/config.json` (`"harnessLoras"`), project `.bs/config.json` (`"harnessLoras"`), `--lora`, `BS_LORA`, or `/lora`. Because adapter IDs are model-name suffixes rather than executable commands, `"harnessLoras"` is allowed in both user and project `.bs/config.json`.

Precedence from highest to lowest:

1. Runtime override: `--lora <adapter>`, `BS_LORA`, or `/lora <adapter> --session`.
2. Per-harness mapping: `"harnessLoras": { "<harness>": "<adapter>" }` via `bscode harness lora <harness> <adapter> [--project]` or `/lora <adapter> [--project|--user]`.
3. Harness manifest or config entry: `"lora"` (alias `"adapter"`) in `harness.json` or `harnesses.<name>`.
4. None (base model unchanged).

Adapter composition rules:

- Empty or `inherit`: leaves the configured base model unchanged (and clears overrides when saved).
- `none` or `off`: forces the raw base model by stripping any trailing `:<adapter>` or `+<adapter>` suffix (non-OpenRouter providers only; OpenRouter routing tags `:free`, `:nitro`, `:floor`, `:exacto`, and `:online` are preserved, and suffixes before `/` are never stripped).
- Full model ID containing `/`: sent verbatim (for example, `org/model:adapter`).
- Leading `:` or `+`: appended directly to the base model root.
- Bare adapter name (for example, `bscode`): checks the active provider's `models` list for `<base_root>+<adapter>` first (supporting `bs-1.0-tiny+bscode`), otherwise composes `<base_root>:<adapter>` (matching `local/Qwen4-35B-NVFP4:bscode`).

Capability lookups (`context_window_for`, `max_tokens_for`, vision, PDF, reasoning levels) fall back to the base model root when the adapted ID has no separate metadata entry, while wire model resolution preserves the adapter suffix.

```sh
bscode harness init my-agent --lora my-lora
bscode harness lora
bscode harness lora oppi oppi --project
bscode harness lora oppi none
bscode --harness my-agent --lora override
```

Inside the TUI, `/lora [adapter|none|inherit] [--session|--project|--user]` opens a searchable picker with adapters discovered from `<base_root>:*` and `<base_root>+*`, plus custom adapter input. The top status bar renders the effective model ID, `/harness` hints append `lora:<name>` when active, `/session-info` prints `model`, `base_model`, and `lora`, and `/settings` includes a `lora` row.

## Where reasoning shows up

Control reasoning placement globally, per project, per harness, or per session using `reasoningDisplay` (`reasoning_display`), `/reasoning`, `ui.reasoning`, `--reasoning`, or `BS_REASONING_DISPLAY`:

| Mode | Behavior |
| --- | --- |
| `collapsed` | Default. Inline collapsible thought block inside the transcript (`Thought (N bytes)`). |
| `expanded` | Inline thought block expanded live as tokens stream. |
| `status` | One-line live snippet in the running prompt title; transcript stays free of thought blocks. |
| `drawer` | Compact 2 to 3 line live drawer above the prompt while the agent is busy; transcript stays clean. |
| `hidden` | Reasoning output is suppressed. |

`inherit` is also accepted in harness `ui.reasoning` and `/reasoning inherit` so the active harness defers to user or project config.

Precedence from highest to lowest:

1. `/reasoning <mode> --session` (active session override).
2. Active harness `ui.reasoning` (when set to a value other than `inherit`).
3. User or project `reasoningDisplay` (with `showThinking: false` mapping to `hidden`; setting `show_thinking_blocks` to `true` restores `collapsed` if it was `hidden`).

CLI launch flags `--reasoning <mode>` (alias `--reasoning-display`) and `BS_REASONING_DISPLAY` apply on top of config files at startup. Inside the TUI, `Ctrl+E` toggles inline visibility and expansion in every mode.

## Universal `bs-jsonl` wire protocol

`bs-jsonl` uses newline-delimited UTF-8 JSON objects over `stdin` (host to plugin) and `stdout` (plugin to host). Write diagnostics to `stderr`; `bscode` keeps the last 4 KB of `stderr` to enrich error messages on unexpected exit. The host enforces a 32 MiB maximum line buffer and runs the plugin in the session workspace (`cwd`).

Flush `stdout` after every line so streaming tokens, tool cards, and approval prompts appear immediately.

### Host to plugin messages (`stdin`)

Every message includes `"type"`:

```json
{"type":"start","version":1,"cwd":"/path/to/repo","session_id":"abc123","provider":"openrouter","model":"example/model","base_model":"example/model","lora":"","effort":"medium","mode":"ask","sandbox":"workspace-write","base_url":"https://openrouter.ai/api/v1"}
{"type":"config","cwd":"/path/to/repo","session_id":"abc123","provider":"openrouter","model":"example/model","base_model":"example/model","lora":"","effort":"high","mode":"auto","sandbox":"workspace-write","base_url":"https://openrouter.ai/api/v1"}
{"type":"turn","id":1,"prompt":"Fix the failing parser test","images":[{"mime":"image/png","data":"<base64>"}]}
{"type":"approve_response","id":"req-1","decision":"once"}
{"type":"compact"}
{"type":"abort"}
{"type":"shutdown"}
```

Notes on host messages:

- `images` on `turn` is omitted when the user did not attach media.
- `decision` on `approve_response` is `"once"`, `"always"`, or `"deny"`.
- `abort` asks the plugin to stop the active turn cleanly and emit `done`; if the plugin stays unresponsive past the interrupt window, the host closes the pipe and terminates the process group.
- `shutdown` gives the plugin a short grace window to exit before `SIGTERM` and `SIGKILL`.

### Plugin to host events (`stdout`)

Every event includes `"type"`. Aliases in parentheses are interchangeable:

```json
{"type":"ready","name":"my-agent","version":"0.1.0","model":"example/model"}
{"type":"thinking","delta":"Inspecting the failing assertion first..."}
{"type":"delta","delta":"I updated the tokenizer boundary check."}
{"type":"tool_start","tool":"bash","args":{"command":"make test"}}
{"type":"tool_end","tool":"bash","output":"PASS","ok":true}
{"type":"subagent_start","id":"sub-1","index":1,"total":2,"task":"Audit lexer edge cases"}
{"type":"subagent_thinking","id":"sub-1","delta":"Checking escape handling..."}
{"type":"subagent_delta","id":"sub-1","delta":"Lexer handles escaped quotes."}
{"type":"subagent_tool_start","id":"sub-1","name":"read","args":{"path":"src/lexer.c"}}
{"type":"subagent_tool_end","id":"sub-1","name":"read","output":"ok","ok":true}
{"type":"subagent_stats","id":"sub-1","decode_tok_s":92.4,"ttft_ms":180.0}
{"type":"subagent_status","id":"sub-1","text":"running unit check"}
{"type":"subagent_end","id":"sub-1","ok":true,"text":"Lexer verified"}
{"type":"plan","todos":[{"status":"completed","content":"Reproduce failure"},{"status":"in_progress","content":"Patch parser"},{"status":"pending","content":"Re-run tests"}]}
{"type":"status","text":"indexing workspace..."}
{"type":"stats","prompt_tokens":4200,"cached_tokens":3100,"completion_tokens":380,"decode_tok_s":88.5,"ttft_ms":210.0,"total_ms":4290.0}
{"type":"approve","id":"req-1","tool":"bash","summary":"rm -rf build","detail":"Clean build directory","network":false,"escalation":false}
{"type":"error","message":"upstream request timed out"}
{"type":"done","ok":true,"text":"Optional final text","stats":{"prompt_tokens":4200,"completion_tokens":380,"cached_tokens":3100,"ttft_ms":210.0,"total_ms":4290.0}}
{"type":"compact_done","ok":true}
```

Event aliases: `reasoning` aliases `thinking`, and `text` aliases `delta`. Plan item `status` accepts `"pending"`, `"in_progress"`, or `"completed"`.

### 1-to-1 TUI widget mapping

| Event or manifest field | `bscode` TUI widget |
| --- | --- |
| `ui.badge`, `ui.color`, harness `name` | Clickable top-bar harness pill (opens `/harness` picker). |
| `thinking` / `reasoning` | Collapsible or expanded thought block, prompt-title snippet (`status`), or live drawer above the prompt (`drawer`), governed by reasoning precedence. |
| `delta` / `text` | Streaming Markdown assistant entry. |
| `tool_start`, `tool_end` | Collapsible tool card with spinner while running, pass/fail glyph when done, and diff highlighting for `-`/`+` lines (`Ctrl+O` or `Enter` expands). |
| `subagent_*` | Subagent progress card in the transcript plus full-screen viewer via `Ctrl+G` or click (`[ <- Back ]`, `[ < Prev ]`, `[ Next > ]`). |
| `approve` | Interactive approval modal (`y` once, `a` always, `n` deny, `Enter` on empty prompt, `Esc` deny); host replies with `approve_response`. |
| `plan` | Plan checklist block (`[x]`, `[~]`, `[ ]`) and `/view-plan` modal (`Ctrl+T`). |
| `status` | Notice or muted status line in the transcript. |
| `stats` | Top-bar metrics: `TTFT`, `tok/s`, `cache %`, and `ctx` token totals. |
| `error` | Error notice in transcript (and `stderr` in headless plain mode). |
| `done`, `compact_done` | Ends active turn or `/compact` request and records assistant usage into the session log. |

## Minimal porting recipes

### Python `bs-jsonl` adapter skeleton

Save this script as `~/.bs/harnesses/my-agent/run.py`, run `chmod +x run.py`, and point `harness.json` at `"./run.py"`:

```python
#!/usr/bin/env python3
import json, sys, time

def emit(obj):
    sys.stdout.write(json.dumps(obj) + "\n")
    sys.stdout.flush()

emit({"type": "ready", "name": "my-agent", "version": "0.1.0"})

for raw in sys.stdin:
    msg = json.loads(raw)
    kind = msg.get("type")
    if kind == "turn":
        prompt = msg.get("prompt", "")
        t0 = time.monotonic()
        emit({"type": "thinking", "delta": f"Planning reply for: {prompt}\n"})
        emit({"type": "tool_start", "name": "echo", "args": {"prompt": prompt}})
        emit({"type": "tool_end", "name": "echo", "output": prompt, "ok": True})
        answer = f"Handled: {prompt}"
        emit({"type": "delta", "text": answer})
        ms = (time.monotonic() - t0) * 1000.0
        emit({"type": "stats", "prompt_tokens": 16, "completion_tokens": 8, "total_ms": ms})
        emit({"type": "done", "ok": True, "text": answer})
    elif kind == "compact":
        emit({"type": "compact_done", "ok": True})
    elif kind == "abort":
        emit({"type": "done", "ok": False})
    elif kind == "shutdown":
        break
```

Replace the body of `if kind == "turn":` with your agent loop. Emit `approve` and block reading `stdin` until `approve_response` arrives if your tool needs user permission.

### Custom `pi-rpc` or `codex-rpc` wrappers

If your agent already speaks `pi-rpc` or `codex-rpc`, register it with custom badge, color, and reasoning placement:

```sh
bscode harness add my-pi \
  --protocol pi-rpc \
  --cmd my-pi-wrapper \
  --arg --mode --arg rpc \
  --badge MY-PI \
  --color cyan \
  --reasoning status

bscode harness add my-codex \
  --protocol codex-rpc \
  --cmd my-codex \
  --arg app-server --arg --listen --arg stdio:// \
  --badge CODEX \
  --color magenta \
  --reasoning drawer
```

Use `--protocol bs-jsonl` with `bscode harness add` if you prefer storing a `bs-jsonl` entry directly in `~/.bs/config.json` instead of `~/.bs/harnesses/<name>/harness.json`.

### Debugging adapters

Probe discovery and binary resolution across all built-in, config, and plugin harnesses:

```sh
bscode harness doctor
```

Run the plugin handshake smoke test (`ready`, `turn`, and `done`) with machine-readable output:

```sh
bscode harness test my-agent --json
```

Inspect every emitted event end to end in headless mode:

```sh
bscode --harness my-agent -p "hi" --output-format streaming-json
```
