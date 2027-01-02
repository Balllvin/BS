# BS

```
██████╗ ███████╗
██╔══██╗██╔════╝
██████╔╝███████╗
██╔══██╗╚════██║
██████╔╝███████║
╚═════╝ ╚══════╝
```

BS (`bscode`) is a bring-your-own-key terminal coding agent written in pure C11 (`<= 500` lines per source module). It provides a zero-dependency native binary (`~500 KB` Linux / `~540 KB` macOS), a direct ANSI/VT100 Markdown TUI, headless CLI, isolated background virtual screens (`screen`), background shell jobs (`Ctrl+B`, `bg_job`, `timer`), and pinned-TLS cross-computer peer mesh (`bscode peerd`).

One [OpenRouter API key](https://openrouter.ai/keys) is all you need to start —
free models work out of the box, with no vendor account or telemetry. Any
OpenAI-compatible endpoint (OpenAI, Groq, Together, Ollama, LM Studio, llama.cpp,
vLLM, or a custom URL) is also supported.

## Install

Requires no runtime dependencies (lazily loads system `libssl` / `libzstd` when needed).

From the latest release (SHA-256 verified native binary):

```sh
curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
```

Optional environment flags:
- `BSCODE_VERSION=2.2.0` — install a specific version (default: `latest`)
- `BSCODE_PREFIX=~/.local` — install prefix (default: `~/.local`)

From source:

```sh
git clone https://github.com/Balllvin/BS.git
cd BS
make
sh install.sh --local
bscode doctor
```

> Why is the command `bscode`? `bs` collides with the classic BSD battleship
> game (`bs(6)`) and existing `bs` packages on npm, PyPI, and crates.io.

## Quickstart

```sh
cd your-project
bscode                              # fullscreen TUI
bscode "fix the failing test"       # TUI with an initial prompt
bscode -p "explain src/cli.ts"      # headless: print the answer and exit
bscode -p "what is this?" -i shot.png
bscode -r <session-id>              # resume a saved session
```

On first run without a key, `bscode` prompts for your OpenRouter key (masked),
validates it against OpenRouter's `/api/v1/key`, and stores it in
`~/.bs/keys.json` (`0600`). Setting `OPENROUTER_API_KEY` or `BS_OPENROUTER_API_KEY`
in your environment skips the prompt.

## TUI & Keybindings

| Key | Action |
| --- | --- |
| `Enter` | Send prompt (queues while the agent is busy; `/queue` lists queued prompts) |
| `\` then `Enter` | Insert a newline |
| `Shift+Tab` | Cycle permission mode (`ask` → `plan` → `auto` → `always-approve`) |
| `Ctrl+C` | Clear prompt; stop active turn on empty prompt; press twice to quit |
| `Ctrl+X` | Stop running turn (when idle: open shortcuts) |
| `Esc` | Close a menu or dialog (`Esc Esc` stashes and clears the draft; does not stop a turn) |
| `Ctrl+.` | Open all shortcuts (`/shortcuts`; also `?` in chat) |
| `Ctrl+\` | Open dashboard (`/dashboard`: current session, subagents, saved sessions) |
| `Ctrl+G` | Open full-screen subagent viewer (`[ <- Back ]`, `[ < Prev ]` / `[ Next > ]`) |
| `Tab` | Complete slash command, or toggle focus between prompt and chat |
| `↑` / `↓` (prompt) | Move across lines, then through prompt history |
| `↑` / `↓`, `k` / `j` (chat) | Select previous / next block (`Shift+←/→` jumps by turn, `g`/`G` first/last) |
| `←` / `→`, `h` / `l` (chat) | Collapse / expand selected block (`Enter` / `o` opens subagent card full screen or folds/unfolds; `Space` opens subagent or returns to prompt) |
| `Ctrl+S` | Stash draft, or restore stash on an empty prompt |
| `Ctrl+O` | Toggle block expansion (`always-approve` / blocks) |
| `Ctrl+B` | Move active shell command to background (`/bg`) |
| `Ctrl+N` / `Ctrl+R` | New session / resume session |
| `Ctrl+P` or `/` | Open command menu |
| `F2` | Open settings |
| `Ctrl+E` / `Ctrl+T` | Toggle thinking blocks / show plan (todo list) |
| `!cmd` | Run a local shell command yourself (unsandboxed, not sent to the model) |
| `Ctrl+V` / `Super+V` | Attach image or text from clipboard |
| `PgUp` / `PgDn`, `Ctrl+U` / `Ctrl+D` | Scroll transcript |

Mouse support in fullscreen mode: click subagent cards to open the full-screen viewer, click tool/thought blocks to toggle
them, click the prompt to focus it, and use the wheel to scroll. Hold `Shift`
(macOS Terminal: `Fn`, iTerm2: `Option`) while dragging to select text. Disable
with `/mouse off`, `--no-mouse`, or `BS_NO_MOUSE=1`.

## Models, Reasoning & Providers

By default BS uses free OpenRouter models with automatic fallback on rate limits
(`429`) or provider errors:

```sh
bscode models                     # curated models + reasoning capabilities
bscode models --live [--vision]   # live OpenRouter free models
bscode -m openrouter:model-id     # run with a specific model
bscode --reasoning-effort high    # set reasoning effort (where supported)
bscode --variant nitro            # OpenRouter routing variant (nitro|floor|exacto|off)
```

Bring your own OpenAI-compatible or local provider:

```sh
bscode providers add ollama
bscode providers add lmstudio
bscode providers add my-llm --base-url http://127.0.0.1:8080/v1 --models my-model --no-key
bscode providers detect             # probe localhost for Ollama / LM Studio
bscode providers vision my-llm my-model
bscode providers reasoning my-llm my-model --levels low,medium,high
bscode config set provider my-llm && bscode config set default_model my-model
```

BS includes the `bs-local` skill (`skills/bs-local/SKILL.md`), which guides
agents through sizing `max_agents` from RAM/VRAM, configuring prefix/KV caching,
`kv_cache_ttl`, and `compact_threshold` for local inference servers.

### BS-1.0-Nano, SoloSpec, and `harness_mode`

For local `BS-1.0-Nano` (`3B-Based-Looper` / `3B-Based-Looper-QAD` with a SoloSpec
adapter), `bscode` shows server-reported speculative decoding acceptance
(`spec <pct>% (<accepted>/<proposed>)`) in the TUI status bar whenever
`spec_proposed > 0`.

Select how tools are exposed with `--harness-mode` or `bscode config set harness_mode <mode>`:
- `ptc` (default): exposes core and enabled tools plus `run_code`.
- `ptc-only`: DeepSeek-harness single-tool mode that exposes only `run_code` and appends async Python `tools.<name>(...)` declarations to the system prompt for allowed core, web, subagent, and MCP tools.
- `standard`: exposes core and enabled tools without `run_code`.

### Switching Harnesses

Run `bscode` with the built-in loop or delegate turns to an external RPC harness
via `--harness <name>`, `BS_HARNESS`, `bscode harness`, the clickable pill in
the TUI top bar, or `/harness [--session|--project]`:

- Built-ins: `native`, `pi` (`pi-rpc`), `oppi` (`pi-rpc`), `omp` (`pi-rpc`), and `codex` (`codex-rpc`).
- Drop-in plugins: add `~/.bs/harnesses/<name>/harness.json` (auto-discovered, speaking universal `bs-jsonl`, `pi-rpc`, or `codex-rpc`), scaffold with `bscode harness init <name> [--lora <adapter>]`, and verify the handshake with `bscode harness test <name>`.
- Per-harness LoRA adapters: keep one base model and bind adapters per harness via `"lora"` in `harness.json`, `"harnessLoras"` in user or project `config.json`, `bscode harness lora`, `--lora` / `BS_LORA`, or `/lora [--session|--project|--user]`.
- Reasoning placement: choose `collapsed`, `expanded`, `status`, `drawer`, or `hidden` via `/reasoning`, `--reasoning`, `BS_REASONING_DISPLAY`, or harness `ui.reasoning` (`Ctrl+E` toggles inline visibility in every mode).
- Manage from CLI: `bscode harness list|doctor|use <name> [--project]|lora [name] [adapter|none|clear|inherit] [--project] [--json]|init <name>|test <name> [--json]|add <name> --protocol bs-jsonl|pi-rpc|codex-rpc --cmd <bin> [--lora <a>] [--badge b] [--color c] [--reasoning m]|remove <name>`.
- Custom entries live under `"harnesses"` in `~/.bs/config.json` (fields: `protocol`, `command`, optional `lora`, `args`, `env`, `description`, `ui`); project `.bs/config.json` blocks `harnesses` for security, while `"harnessLoras"` is allowed in both user and project config.
- When `bscode`'s active provider is `openrouter`, `codex` uses its own configured default model.

See [HARNESSES.md](HARNESSES.md) (or `/docs harnesses` inside `bscode`) for the
`harness.json` schema, `bs-jsonl` wire protocol, TUI widget mapping, and Python
adapter skeleton.

## Modes & Sandboxing

| Mode (`--permission-mode`) | Sandbox | Approvals |
| --- | --- | --- |
| `plan` | `read-only` | Edits and commands blocked; explores and writes a plan |
| `default` / `ask` (default) | `workspace-write` | Prompts before edits, shell commands, and network access |
| `auto` (`acceptEdits`) | `workspace-write` | Auto-approves in-sandbox tools; network and escalation still ask |
| `dont-ask` (`dontAsk`) | `workspace-write` | Declines anything that would ask |
| `always-approve` (`bypassPermissions`) | none (`danger-full-access`) | Unsandboxed, no approvals (requires explicit flag or TUI confirmation) |

Headless (`-p`) exit codes:
- `0` — completed
- `1` — turn or runtime error
- `2` — invalid usage or unsupported flag
- `3` — a tool call was declined (pass `--allow-declines` to exit `0`)
- `4` — selected model does not support image input

See [SECURITY.md](SECURITY.md) for sandbox isolation, credential hiding, and
destructive command guards, and [COMMANDS.md](COMMANDS.md) for the full CLI,
slash-command, and settings reference.

## Images, Subagents, MCP & Skills

- **Images**: attach PNG, JPEG, GIF, or WebP via `@path`, pasted paths,
  `/image <path>`, `Ctrl+V`, or `-i <path>`. If your active model does not
  support images, BS prompts or falls back to `vision_model` for that turn.
- **Subagents**: configure parallel concurrency with `max_subagents` (default 40)
  and `max_agents` (`/max-agents`), or assign specialized models/efforts with
  `/subagents` and `/subagent-effort`.
- **MCP**: manage servers with `bscode mcp list|add|remove|enable|disable|doctor`.
- **Skills**: BS loads project skills from `.bs/skills/`, user skills from
  `~/.bs/skills/`, and bundled skills (`bs-local`). Shared `~/.agents/skills/`
  folders are opt-in (`--agents-skills` or `bscode config set agents_skills true`).

## Updating

```sh
bscode update              # download, verify SHA-256 + manifest, and stage update
bscode update --check      # check for newer releases without installing
bscode update --verify     # audit every installed file against the release manifest
```

Public builds default to `Balllvin/BS`. `BSCODE_UPDATE_REPO` overrides the
repository at runtime. Release packaging (`node scripts/release.mjs --repo
owner/name`) sets the binary and bundled installer to the chosen repository.
The already-shipped v3.0.1 public build can use `BSCODE_UPDATE_REPO=Balllvin/BS`
for its next update once the corrected release is available.

### Clean reinstall

If an installation is damaged or fails verification, run `install.sh` cleanly
against the same prefix (your keys, config, and sessions in `~/.bs` are kept):

```sh
curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
```

## Development & Contributing

Requirements: C11 compiler (`gcc` or `clang`), `make`, `python3` (for E2E), `node` (for brand/release scripts).

```sh
make check-structure   # verify <= 500 lines per C/H file, <= 48 src files, 0 Swift
make                   # build stripped LTO -O3 release binary -> build/bscode
make test              # run consolidated C unit test suite (test_bscode)
make asan              # run C unit tests under ASan/UBSan/LSan
python3 tests/e2e.py   # run end-to-end CLI/agent/peerd/TUI tests
node scripts/brand-check.mjs
```

Repository layout & invariants:
- `src/` — modular C11 source (`core/`, `net/`, `agent/`, `tools/`, `tui/`, `cli/`), strictly `-std=c11 -Wall -Wextra -Wshadow`, `<= 500` lines per file, `<= 48` source/header files, zero Swift/Node/Rust runtime deps, one owner per shared job (`Buf`, `Arena`, `Json`, HTTP/process helpers).
- `skills/bs-local/` — bundled local-model bring-up skill.
- `tests/` — consolidated C unit suite (`test_bscode.c`) and Python E2E suite (`e2e.py`).
- `scripts/` — brand check and release packager (`make check-structure` validates the repo structure).

## Credits & License

Licensed under the [MIT License](LICENSE). See [CREDITS.md](CREDITS.md),
[NOTICE](NOTICE), and `licenses/third-party/` for third-party attributions.
