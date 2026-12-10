---
name: bs-local
description: 'Use when bringing up or tuning a local model in bscode (Splash on Apple Silicon, Ollama, LM Studio, llama.cpp, vLLM, or a custom OpenAI-compatible URL). Owns provider setup, parallel agent sizing, prefix/KV caching, Splash NVFP4 TTFT tuning, SSD cache TTL expiry, and compaction. Triggers: /bs-local, "local model", "Splash", "nvfp4", "cache hit", "prefix cache", "prompt cache", "KV cache", "TTFT", "slow first token", "Ollama", "LM Studio", "llama.cpp", "vLLM", "parallel agents", "max_agents", "kv_cache_ttl", "compact_threshold".'
---

# BS local

Bring up a local model in `bscode` v2.2.1 with a registered provider, a bounded agent count, active prefix caching, SSD state persistence, and compaction tuned to the context window. Every step names the C11 module that implements it so you can verify the wiring directly.

## Where things live

`bscode` v2.2.1 is pure C11 under `src/` with no Node, TypeScript, or external harness layer (`42` source files, `2` shared headers `src/bs.h` + `src/bs_agent.h`).

| Concern | C11 source |
| --- | --- |
| Settings keys, aliases, env overrides (`BS_MAX_AGENTS`, `BS_KV_CACHE_TTL`, `BS_COMPACT_THRESHOLD`), `~/.bs/config.json` and `<repo>/.bs/config.json` I/O | `src/core/config_core.c` (`CFG_FIELDS`, `ENV_MAP`, `config_load`, `setting_apply`) |
| Provider presets (`ollama` 11434, `lmstudio` 1234, cloud presets), `balllvin/` loopback labels, SSD KV cache expiry | `src/core/config_models.c` (`PRESETS`, `display_model_id`, `sweep_kv_cache`) |
| CLI subcommands (`providers`, `config`, `sessions`, `doctor`, `peers`) | `src/cli/cli.c` (`cmd_providers`, `cmd_config`, `sessions_cli`) |
| OpenAI-compatible request builder (`stream_options.include_usage`), SSE parser (TTFT/tok/s/`cached_tokens`), streaming loop breaker | `src/net/llm.c` (`build_openai_request`, `has_repetition_loop`) |
| GitHub release self-update & `bscode inspect` | `src/net/update.c` (`update_cli`, `inspect_cli`) |
| Session startup, boot `sweep_kv_cache(kv_cache_ttl)` call, `chat_search` (`chat_search_tool`) & tool schema assembly | `src/agent/agent_session.c`, `src/agent/sessions_query.c` |
| Turn loop, system prompt, parallel read-only tool batches, and context budget extension | `src/agent/agent_turn.c` (`build_system_prompt`, `agent_run_turn`) |
| Parallel `subagent` pthread execution and live event relay | `src/agent/agent_subagent.c` (`bs_agent_run_subagent_batch`, `bs_agent_run_subagent_one`) |
| Context compaction (`compact_threshold`, default `250000` tokens; hybrid C-forensic + `effort="low"`) and recovery | `src/agent/agent_compact.c` (`agent_compact`, `bs_agent_recover_llm_error`) |
| Built-in tools, alphabetical skill discovery, foreground/background `bash` | `src/tools/tools_exec.c` (`builtin_tool_schemas`, `discover_skills`, `tool_bash`) |
| Background process table, `bg_job`, `timer` | `src/tools/bgjobs.c` |
| Isolated background virtual display (`screen`) and approval-gated 5-tile separation | `src/tools/screen.c` (`screen_macos.c`, `screen_linux.c`) |
| TUI slash commands (`/max-agents`, `/subagents`, `/subagent-view`, `/compact`, `/settings`, `/bg`, `/always-approve`) | `src/tui/tui_commands.c`, `src/tui/tui_input.c`, `src/tui/tui_render.c`, `src/tui/tui_transcript.c` |
| Stacked subagent cards and full-screen subagent viewer (`MODAL_SUBAGENT`, `Ctrl+G`, `[ <- Back ]`) | `src/tui/tui_subagent.c` (`tui_subagent_handle_event`, `tui_render_subagent_modal`) |

## Why prefix hits matter

Local inference servers are stateless across HTTP requests, so every turn resends the system prompt, tool definitions, and conversation history. The server keeps KV pages and recurrent states from earlier requests and reuses them only while the leading token prefix matches byte-for-byte. On a cache hit, the server prefills only the new tail; on a miss, it re-prefills the whole conversation from the point of divergence.

## Bring-up

Run these steps once per local server.

### 1. Register the provider

```sh
bscode providers add ollama        # preset http://127.0.0.1:11434/v1, no key
bscode providers add lmstudio      # preset http://127.0.0.1:1234/v1, no key
bscode providers add splash --base-url http://127.0.0.1:8000/v1 --models <id> --no-key
bscode providers add llama --base-url http://127.0.0.1:8080/v1 --models <id> --no-key
bscode config set provider <name> && bscode config set default_model <id>
```

Check real model IDs against the server's `/v1/models` response rather than guessing. Localhost endpoints display as `balllvin/<model>` in the TUI while sending the raw wire model ID (`src/core/config_models.c`). Verify the saved entry in `~/.bs/config.json` with `bscode providers list` and `bscode doctor`.

### 2. Size parallel agents

Set `max_agents` to fit RAM or VRAM and match the server's concurrent request slots:

- `budget`: memory you can spare for inference (roughly 60% of unified RAM on macOS, leaving headroom for the OS and tools).
- `model`: resident model weight size reported by the server startup log.
- `kv`: per-slot KV and recurrent state footprint at the configured context length.
- `slots = floor((budget - model) / kv)`, then `max_agents = min(slots, server_slots)`.

Exceeding the server's slot count evicts live KV or state from active slots and forces full re-prefills. If `slots` is below 1, tell the user instead of setting `max_agents 0`, because `0` disables the cap rather than blocking concurrency. Setting `max_agents 1` removes the `subagent` tool entirely, and `max_subagents` (default `40`) caps child sessions on its own (`src/agent/agent_turn.c`, `src/core/config_core.c`).

```sh
bscode config set max_agents 5
# or inside the TUI: /max-agents 5
```

### 3. Configure the server for prefix and SSD caching

#### Splash on Apple Silicon (NVFP4 TTFT optimization)

For sub-second TTFT on long-context QSA / DeltaNet models on a 64 GB Mac, launch Splash (`incoai/splash`) with:

```sh
splash serve <owner/repo> \
  --kv-format nvfp4 \
  --state-format fp32 \
  --cached-states exact \
  --activations bf16 \
  --weights fast \
  --ple-memory 2147483648 \
  --persistent-cache \
  --cache-dir ~/.bs/kv-cache-splash \
  --max-cache-disk 32G \
  --cache-history-spacing 4096 \
  --max-memory 48G \
  --max-concurrent-requests 5 \
  --max-context 262144
```

Each flag group serves a distinct constraint in `serve_options.py`:

- `--kv-format nvfp4 --max-memory 48G --max-concurrent-requests 5 --max-context 262144` packs 262k context across 5 concurrent lanes inside a 48 GB Metal budget using native E2M1+E4M3 KV storage.
- `--state-format fp32 --cached-states exact` holds running recurrent states in FP32 and persists exact FP32 states instead of quantizing cached states to INT8, preventing state-restore drift.
- `--activations bf16 --weights fast` keeps BF16 activation precision while loading 16-bit hyper-connection and head weights in AF4_G64 / AF6_G64 format for higher memory bandwidth.
- `--ple-memory 2147483648` caps the RAM row cache of the PLE n-gram table at 2 GiB and streams cold rows from SSD instead of pinning the full table in RAM.
- `--persistent-cache --cache-dir ~/.bs/kv-cache-splash --max-cache-disk 32G --cache-history-spacing 4096` persists KV pages and recurrent states to SSD across restarts under a 32 GB quota, writing history checkpoints every 4096 tokens (the minimum allowed spacing, half the 8K default) so prefix edits or compaction recompute at most 4K tokens.

Why TTFT spikes to ~12.5s: omitting `--persistent-cache` or `--max-cache-disk` (or passing `--max-cache-disk 0`) drops SSD state across restarts or memory pressure, forcing a full prompt re-prefill. Even with SSD caching enabled, a diverging prefix or evicted state leaves KV pages without a matching recurrent state. Watch `/metrics` on the Splash server: rising `splash_cache_reuse_ends_total{reason="kv_without_state"}` or `splash_state_evictions_total` explains why `splash_ttft_p50_milliseconds` jumps from sub-second to ~12.5s.

#### Other local servers

| Server | Recommended prefix-cache knobs |
| --- | --- |
| Ollama | `OLLAMA_NUM_PARALLEL` (match `max_agents`), `OLLAMA_KEEP_ALIVE`, `OLLAMA_CONTEXT_LENGTH`, `OLLAMA_KV_CACHE_TYPE=q8_0` |
| LM Studio | Prompt caching enabled (default), JIT auto-evict off, fixed context length |
| llama.cpp (`llama-server`) | `--parallel <N> --ctx-size <total_ctx> --cont-batching --cache-reuse 256 --flash-attn --cache-ram 8192` |
| vLLM | `--enable-prefix-caching` (default on in v1), `--max-num-seqs <N>` |

For `llama-server`, remember `--ctx-size` is split across all `--parallel` slots (for example, `131072` across `4` slots yields `32768` tokens per slot).

### 4. Warm the prefix and keep SSD cache clean

Send one short throwaway turn (`"reply with ok"`) after starting the server so the system prompt and tool schemas prefill once.

`kv_cache_ttl` defaults to `24` hours (`0` disables expiry; configure via `bscode config set kv_cache_ttl <hours>` or `BS_KV_CACHE_TTL`). On session boot, `sweep_kv_cache` (`src/core/config_models.c`, called from `src/agent/agent_session.c`) deletes files in `~/.bs/kv-cache` and `~/.bs/kv-cache-splash` whose mtime is older than the TTL.

## Runtime behavior in v2.2.1

### Telemetry, output caps, and auto-continuation

`src/net/llm.c` always sends `"stream":true,"stream_options":{"include_usage":true}` on OpenAI-compatible calls and omits `max_tokens` caps on loopback and private LAN endpoints (`is_loopback_url`, `is_private_peer_url`). It also parses server TTFT, decode tok/s, and `cached_tokens` from SSE frames and breaks streaming repetition loops (`has_repetition_loop`). On length cutoffs, `agent_run_turn` (`src/agent/agent_turn.c`) automatically continues up to `auto_continue` (default `5`).

### Byte-stable prefix & `chat_search`

Keep `messages[0]`, the tool schema array, and skill ordering stable while a session is hot. Mode switching should keep the leading system message invariant, and skills should stay in deterministic order; changing active tools, toggling `--agents-skills` mid-run, or switching models forces a cold prefix. Keep `subagent_model inherit` locally so `subagent` calls reuse the warmed server instead of loading a second model. Use the built-in `chat_search` tool (`src/agent/sessions_query.c`) to query prior turns or previous sessions by keyword instead of stuffing redundant logs into the context window.

### Parallel subagents, viewer, and approvals

`bscode` runs multiple `subagent` tool calls in the same assistant turn in parallel (`bs_agent_run_subagent_batch` in `src/agent/agent_subagent.c`, bounded by `max_agents`, `max_subagents`, and depth `< 3`). Each subagent renders as its own stacked card in the transcript (`src/tui/tui_subagent.c`), and clicking any card or pressing `Enter` / `Ctrl+G` / `/subagent-view` opens a full-screen viewer with a clickable `[ <- Back ]` button and `[ < Prev ]` / `[ Next > ]` switching. Mode changes via `Shift+Tab`, `/always-approve`, `/mode`, or clicking the top bar mode indicator save `~/.bs/config.json` (`permission_mode`), so `always-approve` persists across sessions unless `--session` is passed.

### Background jobs and virtual display isolation

Press `Ctrl+B` during a foreground shell command (`src/tui/tui_input.c`) to adopt it into `src/tools/bgjobs.c` and inspect or wait on it with `/bg`, `bg_job`, or `timer`. Use `screen` (`src/tools/screen.c`) for GUI, browser, or TUI automation so headless virtual displays stay isolated from user workspaces (`user_tiles`).

### Compaction

Leave `compact_threshold` at its default `250000` tokens for Splash 262k contexts (`src/agent/agent_compact.c`); values `<= 100` remain interpreted as context-window percentages for smaller models. Hybrid compaction builds an instant C-forensic digest plus an `effort="low"` summary while keeping at least 6 trailing messages and intact `assistant.tool_calls`/`tool` pairs. Keep tool output concise with targeted searches rather than whole-file dumps so compaction fires less often and the warm SSD prefix stays valid.

## Verify a live run

1. Check `/metrics` on Splash: `splash_ttft_p50_milliseconds` should stay sub-second on follow-up turns, and `splash_cache_reuse_ends_total{reason="kv_without_state"}` and `splash_state_evictions_total` should stay flat.
2. Check the TUI footer and busy line (`src/tui/tui_render.c`) or `bscode usage`: prompt-cache hit rates should climb after turn 1 without full re-prefills.
3. If every turn re-prefills the whole context, check whether `max_agents` exceeds `--max-concurrent-requests`, whether `--persistent-cache` or `--max-cache-disk` was dropped, or whether `messages[0]` / tool definitions changed between turns.
