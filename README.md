# BS

```
██████╗ ███████╗
██╔══██╗██╔════╝
██████╔╝███████╗
██╔══██╗╚════██║
██████╔╝███████║
╚═════╝ ╚══════╝
```

BS (`bscode`) is a bring-your-own-key terminal coding agent. It provides a
fullscreen TypeScript/Ink TUI and headless CLI built on
[DeepSeek Harness](https://github.com/deepseek-ai/deepseek-harness).

One [OpenRouter API key](https://openrouter.ai/keys) is all you need to start —
free models work out of the box, with no vendor account or telemetry. Any
OpenAI-compatible endpoint (OpenAI, Groq, Together, Ollama, LM Studio, llama.cpp,
vLLM, or a custom URL) is also supported.

## Install

Requires **Node.js 22.19 or newer**.

From the latest release (SHA-256 verified, reproducible shrinkwrap install):

```sh
curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
```

Optional environment flags:
- `BSCODE_VERSION=1.0.0` — install a specific version (default: `latest`)
- `BSCODE_PREFIX=~/.local` — install prefix (default: `~/.local`)
- `BSCODE_INSTALL_NODE=1` — fetch a private Node.js 22 runtime for `bscode` if your system Node is older than 22.19

From source:

```sh
git clone https://github.com/Balllvin/BS.git
cd BS
npm ci
npm run build
npm link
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
| `Ctrl+[` / `Ctrl+]` | Previous / next subagent block |
| `Tab` | Complete slash command, or toggle focus between prompt and chat |
| `↑` / `↓` (prompt) | Move across lines, then through prompt history |
| `↑` / `↓`, `k` / `j` (chat) | Select previous / next block (`Shift+←/→` jumps by turn, `g`/`G` first/last) |
| `←` / `→`, `h` / `l` (chat) | Collapse / expand selected block (`Enter` folds/unfolds; `o` opens fullscreen; `Space` returns to prompt) |
| `Ctrl+S` | Stash draft, or restore stash on an empty prompt |
| `Ctrl+O` | Toggle `always-approve` (with confirmation) |
| `Ctrl+N` / `Ctrl+R` | New session / resume session |
| `Ctrl+P` or `/` | Open command menu |
| `F2` | Open settings |
| `Ctrl+E` / `Ctrl+T` | Toggle thinking blocks / show plan (todo list) |
| `!cmd` | Run a local shell command yourself (unsandboxed, not sent to the model) |
| `Ctrl+V` | Attach image from clipboard |
| `PgUp` / `PgDn`, `Ctrl+U` / `Ctrl+D` | Scroll transcript |

Mouse support in fullscreen mode: click tool/thought/subagent blocks to toggle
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

### Recommended Local Models & BS Adapters

Use these in-house harness-adapted LoRA adapters tuned for `bscode`
([`Balllvin/BS`](https://github.com/Balllvin/BS)) and DeepSeek Harness
(`@deepseek-ai/dsh`) **PTC mode** (works with agent teamwork **on** or **off**):

| Family | BS Adapter | Apple Silicon / MLX | NVIDIA / Non-MLX (or Custom Runtime) |
| --- | --- | --- | --- |
| **Mini** | [`balllvin/BS-0.5-Mini`](https://huggingface.co/balllvin/BS-0.5-Mini) | [`balllvin/Inkling-2-Mini-MLX`](https://huggingface.co/balllvin/Inkling-2-Mini-MLX) (`--adapter balllvin/BS-0.5-Mini`) | [`thinkingmachines/Inkling-2-Mini`](https://huggingface.co/thinkingmachines/Inkling-2-Mini) |
| **Tiny** | [`balllvin/BS-0.5-Tiny`](https://huggingface.co/balllvin/BS-0.5-Tiny) | [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX) (`--adapter bs-0.5-tiny=balllvin/BS-0.5-Tiny`) | [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4) |

### Colab GPU Portal (`colab-portal`)

Run GPU inference on Google Colab while `bscode` edits files and runs tests
on your local CPU via an encrypted bidirectional OpenSSH portal —
[`Balllvin/colab-portal`](https://github.com/Balllvin/colab-portal):

```sh
# Serve a Colab GPU OpenAI endpoint + reverse sandboxed local CPU bridge and register BS Code:
colab-portal serve balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4 --adapter balllvin/BS-0.5-Tiny --gpu T4 --bscode

# Or stream a local model directory directly over SSH (no HF upload needed):
colab-portal serve ./my-local-model --backend transformers --gpu L4 --local-exec --workspace . --bscode
```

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

### Clean reinstall

If an installation is damaged or fails verification, run `install.sh` cleanly
against the same prefix (your keys, config, and sessions in `~/.bs` are kept):

```sh
curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
```

## Development & Contributing

Requirements: Node.js >= 22.19, `npm`.

```sh
npm ci                 # install exact dependencies from npm-shrinkwrap.json
npm run build          # compile TypeScript -> dist/
npm test               # run the test suite
npm run brand-check    # verify branding and license boundaries
```

Repository layout:
- `src/` — TypeScript CLI, config, harness bridge, update/integrity, and Ink TUI (`src/tui/`)
- `harness-plugin/` — ACP plugins loaded into DeepSeek Harness (bridge, shell guard, OpenRouter web, session watch)
- `skills/bs-local/` — bundled local-model bring-up skill
- `test/` — unit and integration test suite
- `scripts/` — build, test runner, brand check, and release packager

## Credits & License

Licensed under the [MIT License](LICENSE). See [CREDITS.md](CREDITS.md),
[NOTICE](NOTICE), and `licenses/third-party/` for third-party attributions.
