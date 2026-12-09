# BS

```
██████╗ ███████╗
██╔══██╗██╔════╝
██████╔╝███████╗
██╔══██╗╚════██║
██████╔╝███████║
╚═════╝ ╚══════╝
```

BS (`bscode`) is a bring-your-own-key terminal coding agent written in pure C11. It provides a
zero-dependency native binary (`~392 KB` Linux / `~443 KB` macOS), a direct ANSI/VT100 TUI,
headless CLI, pinned-TLS peer mesh (`bscode peerd`), and bidirectional cross-OS session sync.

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
- `BSCODE_VERSION=2.1.1` — install a specific version (default: `latest`)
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
bscode -p "explain src/cli.c"       # headless: print the answer and exit
bscode -p "what is this?" -i shot.png
bscode -r <session-id>              # resume a saved session
```

Configure your OpenRouter key with `bscode login` (or `/login` in the TUI),
which stores it in `~/.bs/keys.json` (`0600`), or set `OPENROUTER_API_KEY` or
`BS_OPENROUTER_API_KEY` in your environment.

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
| `Ctrl+O` | Expand / collapse all tool and thinking blocks |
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

Use these fine-tuned models and harness-adapted LoRA adapters built for `bscode`
([`Balllvin/BS`](https://github.com/Balllvin/BS)) **PTC mode** (works with agent
teamwork **on** or **off**):

| Model / Adapter | Role | Apple Silicon / MLX | NVIDIA / Non-MLX (or Custom Runtime) |
| --- | --- | --- | --- |
| **Qwen4-35B-NVFP4** (Recommended) | `35B` MoE (`3B` active) `NVFP4` + bundled coding/agent adapters (`adapters/peft`, `adapters/mlx`) & `dflash2` | [`balllvin/Qwen4-35B-NVFP4`](https://huggingface.co/balllvin/Qwen4-35B-NVFP4) via [`Balllvin/qwen4-mac`](https://github.com/Balllvin/qwen4-mac) (`--lora-adapter .../adapters/peft`) or MLX (`--adapter-path .../adapters/mlx`) | [`balllvin/Qwen4-35B-NVFP4`](https://huggingface.co/balllvin/Qwen4-35B-NVFP4) (`vLLM` `--lora-modules adapter=.../adapters/peft`) |
| **BS-1.0-Tiny** | `1.7B` pure `W4A16_NVFP4` (`1.83 GB`, `256K` ctx) + bundled `bscode_lora/` | — | [`balllvin/BS-1.0-Tiny-NVFP4`](https://huggingface.co/balllvin/BS-1.0-Tiny-NVFP4) (`--lora-modules bscode=.../bscode_lora`) |
| **BS-0.5-Mini** | Rank-32 LoRA+ (`~68 MB`, Apache-2.0) on `Inkling-2-Mini` | [`balllvin/Inkling-2-Mini-MLX`](https://huggingface.co/balllvin/Inkling-2-Mini-MLX) via [`Balllvin/inkling-mac`](https://github.com/Balllvin/inkling-mac) (`--adapter balllvin/BS-0.5-Mini`) | [`thinkingmachines/Inkling-2-Mini`](https://huggingface.co/thinkingmachines/Inkling-2-Mini) + [`balllvin/BS-0.5-Mini`](https://huggingface.co/balllvin/BS-0.5-Mini) |
| **BS-0.5-Tiny** | Rank-48 LoRA (`193 MB`) on `LFM3-1.7B` | [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX) (`--adapter bs-0.5-tiny=balllvin/BS-0.5-Tiny`) | [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4) |
| **Flint** | Abliterated MoE (`NVFP4` / `GGUF`) | [`balllvin/Flint-abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4-MLX) · [`GGUF`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4-GGUF) | [`balllvin/Flint-abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4) |
| **Dory 1.0 4B** | Looped `4B` (`262K` ctx, `NVFP4`) | [`balllvin/Dory1.0-4B-abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/Dory1.0-4B-abliterated-Arete-NVFP4-MLX) via [`Balllvin/brainspa-mlx`](https://github.com/Balllvin/brainspa-mlx) | [`balllvin/Dory1.0-4B-abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/Dory1.0-4B-abliterated-Arete-NVFP4) |
| **SenseNova-Loop-9B** | Looped `9B` (`NVFP4`) | [`balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4-MLX`](https://huggingface.co/balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4-MLX) | [`balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4`](https://huggingface.co/balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4) |
| **Qwen3.8-27B** | `27B` `NVFP4` (MLX / Splash) | [`balllvin/Qwen3.8-27B-NVFP4-MLX`](https://huggingface.co/balllvin/Qwen3.8-27B-NVFP4-MLX) | — |
| **BS-D-1.0-Flash** | Trajectory verifier & multimodal UI/3D judge (Apache-2.0) | [`balllvin/BS-D-1.0-Flash`](https://huggingface.co/balllvin/BS-D-1.0-Flash) | [`balllvin/BS-D-1.0-Flash`](https://huggingface.co/balllvin/BS-D-1.0-Flash) |

### Local Inference Engines & Quickstarts

#### 1. `Qwen4-35B-NVFP4` + Adapter (Recommended — Apple Silicon & NVIDIA Blackwell)

Download the full [`balllvin/Qwen4-35B-NVFP4`](https://huggingface.co/balllvin/Qwen4-35B-NVFP4)
repository so you get the base weights together with the bundled coding/agent
adapters (`adapters/peft`, `adapters/mlx`) and `dflash2` speculative drafter:

```sh
huggingface-cli download balllvin/Qwen4-35B-NVFP4 --local-dir ~/models/Qwen4-35B-NVFP4
```

Serve on Apple Silicon with [`Balllvin/qwen4-mac`](https://github.com/Balllvin/qwen4-mac)
and register with `bscode`:

```sh
git clone https://github.com/Balllvin/qwen4-mac.git && cd qwen4-mac && make all
./splash serve \
  --model local/Qwen4-35B-NVFP4 \
  --model-dir "$HOME/models/Qwen4-35B-NVFP4" \
  --draft-model "$HOME/models/Qwen4-35B-NVFP4/dflash2" \
  --lora-adapter "$HOME/models/Qwen4-35B-NVFP4/adapters/peft" \
  --offline --host 127.0.0.1 --port 8097 \
  --max-context 262144 --ple-memory 2G --kv-format nvfp4 --max-concurrent-requests 5 \
  --state-format fp32 --cached-states exact --activations bf16 --weights fast --verify-rows auto

bscode providers add qwen4 --base-url http://127.0.0.1:8097/v1 --models local/Qwen4-35B-NVFP4 --no-key
bscode --provider qwen4 --model local/Qwen4-35B-NVFP4
```

Native MLX (`adapters/mlx`) and NVIDIA Blackwell `vLLM`
(`--lora-modules adapter=.../adapters/peft`) setup instructions are in the
[`balllvin/Qwen4-35B-NVFP4`](https://huggingface.co/balllvin/Qwen4-35B-NVFP4)
model card.

#### 2. `BS-1.0-Tiny` on NVIDIA GPU (`vLLM`)

Download the `1.83 GB` pure `W4A16_NVFP4` checkpoint + `bscode_lora/` subfolder and
serve both base and harness-adapted modes on one endpoint:

```sh
hf download balllvin/BS-1.0-Tiny-NVFP4 --local-dir ./BS-1.0-Tiny-NVFP4

vllm serve ./BS-1.0-Tiny-NVFP4 \
  --served-model-name bs-1.0-tiny \
  --enable-lora --max-lora-rank 32 \
  --lora-modules bscode=./BS-1.0-Tiny-NVFP4/bscode_lora \
  --reasoning-parser qwen3 --max-model-len 131072 --generation-config vllm \
  --host 127.0.0.1 --port 8080

bscode providers add local --base-url http://127.0.0.1:8080/v1 --models bscode,bs-1.0-tiny --no-key
bscode --provider local --model bscode --harness-mode ptc --team on
```

#### 3. `Inkling-2-Mini` + `BS-0.5-Mini` on Apple Silicon ([`Balllvin/inkling-mac`](https://github.com/Balllvin/inkling-mac))

Native MLX + Metal 4 + ANE server (up to `120 tok/s` single-agent MTP and `117 tok/s`
across 4 concurrent agents; pass `--skip-build` on M1–M4 Macs or
`--no-mtp --cache-limit-gb 2.0` on 32 GB Macs):

```sh
git clone https://github.com/Balllvin/inkling-mac.git && cd inkling-mac
python3 -m venv .venv && source .venv/bin/activate && pip install -e .
inkling-mlx build
inkling-mlx serve --model thinkingmachines/Inkling-2-Mini --adapter balllvin/BS-0.5-Mini --host 127.0.0.1 --port 8095

bscode providers add inkling --base-url http://127.0.0.1:8095/v1 --models inkling-2-mini --no-key
```

#### 4. `Splash` on Apple Silicon ([`Balllvin/splash`](https://github.com/Balllvin/splash) / [`incoai/splash`](https://github.com/incoai/splash))

Metal 4 + DFlash2 speculative decoding + persistent SSD prefix caching
(`~/.bs/kv-cache-splash`) for `Inkling-2-Mini`, `Flint`, and `Qwen3.8-27B`:

```sh
brew install incoai/tap/splash
splash serve --model balllvin/Flint-abliterated-Arete-NVFP4-MLX \
  --persistent-cache --cache-dir ~/.bs/kv-cache-splash --max-cache-disk 32G --port 8000

bscode providers add splash --base-url http://127.0.0.1:8000/v1 --models balllvin/Flint-abliterated-Arete-NVFP4-MLX --no-key
```

#### 5. `Dory 1.0 4B` on Apple Silicon ([`Balllvin/brainspa-mlx`](https://github.com/Balllvin/brainspa-mlx))

```sh
git clone https://github.com/Balllvin/brainspa-mlx.git && cd brainspa-mlx && uv sync
uv run brainspa-mlx serve --model balllvin/Dory1.0-4B-abliterated-Arete-NVFP4-MLX --port 8080

bscode providers add dory --base-url http://127.0.0.1:8080/v1 --models default_model --no-key
```

### Colab GPU Portal (`colab-portal`)

Run GPU inference on Google Colab while `bscode` edits files and runs tests
on your local CPU via an encrypted bidirectional OpenSSH portal —
[`Balllvin/colab-portal`](https://github.com/Balllvin/colab-portal):

```sh
# Serve BS-1.0-Tiny or LFM3 + BS-0.5-Tiny on a Colab GPU and register BS Code:
colab-portal serve balllvin/BS-1.0-Tiny-NVFP4 --gpu L4 --bscode
colab-portal serve balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4 --adapter balllvin/BS-0.5-Tiny --gpu T4 --bscode

# Or serve Inkling-2-Mini + BS-0.5-Mini via Transformers:
colab-portal serve thinkingmachines/Inkling-2-Mini --backend transformers --adapter balllvin/BS-0.5-Mini --gpu L4 --bscode

# Or stream a local model directory directly over SSH (no HF upload needed):
colab-portal serve ./my-local-model --backend transformers --gpu L4 --local-exec --workspace . --bscode
```

## Remote Peers & Session Sync

Connect remote workstations, GPU servers, and saved sessions across macOS and Linux
over pinned TLS 1.3 (`bscode peerd`) with automatic multiplexed SSH fallback:

```sh
bscode peers add workstation --ssh user@host --auto-sync --import
bscode peers daemon install                       # install systemd/launchd peerd service on remote host
bscode peers daemon pair workstation              # pair SHA-256 cert pin + bearer token over SSH
bscode peers status                               # probe reachability, latency, and live model servers
bscode peers import workstation --local --api --with-key
bscode sync                                       # bidirectional cross-OS DSH v4 session sync
bscode providers add remote-llm --ssh-tunnel user@host:8080 --models my-model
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
bscode update              # download, verify SHA-256 checksum, and stage update
bscode update --check      # check for newer releases without installing
bscode update --verify     # print active binary path and SHA-256 checksum
```

### Clean reinstall

If an installation is damaged or fails verification, run `install.sh` cleanly
against the same prefix (your keys, config, and sessions in `~/.bs` are kept):

```sh
curl -fsSL https://github.com/Balllvin/BS/releases/latest/download/install.sh | sh
```

## Development & Contributing

Requirements: C11 compiler (`gcc` or `clang`), `make`, `python3` (for E2E), `node` (for brand/release scripts).

```sh
make                   # build stripped release binary -> build/bscode
make test              # run C unit test suite
make asan              # run C unit tests under ASan/UBSan/LSan
python3 tests/e2e.py   # run end-to-end CLI/agent/peerd/TUI tests
node scripts/brand-check.mjs
```

Repository layout:
- `src/` — C11 CLI, agent, tools, guard, sandbox, sessions, TLS/HTTP, peer mesh, and TUI
- `skills/bs-local/` — bundled local-model bring-up skill
- `tests/` — C unit test suite (`test_bscode.c`) and Python E2E/benchmark suite (`e2e.py`)
- `scripts/` — brand check and release packager

## Credits & License

Licensed under the [MIT License](LICENSE). See [CREDITS.md](CREDITS.md),
[NOTICE](NOTICE), and `licenses/third-party/` for third-party attributions.
