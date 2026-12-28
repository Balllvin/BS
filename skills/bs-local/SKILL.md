---
name: bs-local
description: 'Use when bringing up or tuning a local model in bscode (Splash on Apple Silicon, Ollama, LM Studio, llama.cpp, vLLM, or a custom OpenAI-compatible URL). Owns provider setup, parallel agent sizing, prefix/KV caching, Splash NVFP4 TTFT tuning, SSD cache TTL expiry, and compaction. Triggers: /bs-local, "local model", "Splash", "nvfp4", "cache hit", "prefix cache", "prompt cache", "KV cache", "TTFT", "slow first token", "Ollama", "LM Studio", "llama.cpp", "vLLM", "parallel agents", "max_agents", "kv_cache_ttl", "compact_threshold".'
---

# BS local

Bring up a local model in `bscode` v2.3.5 with a registered provider, a bounded agent count, active prefix caching, SSD state persistence, and compaction tuned to the context window. Every step names the C11 module that implements it so you can verify the wiring directly.

## Where things live

`bscode` v2.3.5 is pure C11 under `src/` with no Node, TypeScript, or external harness layer (shared headers `src/bs.h` and `src/bs_agent.h`).

| Concern | C11 source |
| --- | --- |
| Settings keys, aliases, env overrides (`BS_MAX_AGENTS`, `BS_MAX_TOTAL_AGENTS`, `BS_KV_CACHE_TTL`, `BS_COMPACT_THRESHOLD`), `~/.bs/config.json` and `<repo>/.bs/config.json` I/O | `src/core/config_core.c` (`CFG_FIELDS`, `ENV_MAP`, `config_load`, `setting_apply`) |
| Provider presets (`ollama` 11434, `lmstudio` 1234, cloud presets), `balllvin/` loopback labels, SSD KV cache expiry | `src/core/config_models.c` (`PRESETS`, `display_model_id`, `sweep_kv_cache`) |
| CLI subcommands (`providers`, `config`, `sessions`, `doctor`, `peers`) | `src/cli/cli.c` (`cmd_providers`, `cmd_config`, `sessions_cli`) |
| OpenAI-compatible request builder (`stream_options.include_usage`), SSE parser (TTFT/tok/s/`cached_tokens`), streaming loop breaker | `src/net/llm.c` (`build_openai_request`, `has_repetition_loop`) |
| GitHub release self-update & `bscode inspect` | `src/net/update.c` (`update_cli`, `inspect_cli`) |
| Session startup, boot `sweep_kv_cache(kv_cache_ttl)` call, `chat_search` (`chat_search_tool`) & tool schema assembly | `src/agent/agent_session.c`, `src/agent/sessions_query.c` |
| Turn loop, system prompt, parallel read-only tool batches, and context budget extension | `src/agent/agent_turn.c` (`build_system_prompt`, `agent_run_turn`) |
| Parallel `subagent` pthread execution and live event relay | `src/agent/agent_subagent.c` (`bs_agent_run_subagent_batch`, `bs_agent_run_subagent_one`) |
| Context compaction (`compact_threshold`, default `250000` tokens; hybrid C-forensic + `effort="low"`) and recovery | `src/agent/agent_compact.c` (`agent_compact`, `bs_agent_recover_llm_error`) |
| Built-in tools, `ptc-only` Python SDK signatures, alphabetical skill discovery, foreground/background `bash` | `src/tools/tools_exec.c` (`builtin_tool_schemas`, `builtin_tool_ptc_sdk`, `discover_skills`, `tool_bash`) |
| Background process table, `bg_job`, `timer` | `src/tools/bgjobs.c` |
| Isolated background virtual display (`screen`) and approval-gated 5-tile separation | `src/tools/screen.c` (`screen_macos.c`, `screen_linux.c`) |
| TUI slash commands, status bar metrics including SoloSpec acceptance (`tui_fmt_spec_stats`) | `src/tui/tui_commands.c`, `src/tui/tui_input.c`, `src/tui/tui_render.c`, `src/tui/tui_transcript.c` |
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

Start with the actual server limits from `/status`. Check `memory_plan.budget.maximum_batch_width`, `concurrent_requests`, `lane_state_bytes`, `fixed_runtime_bytes` and the observed state and KV allocations. The advertised maximum context is per request. Available RAM, cache reuse, the sum of live contexts and spill determine how many will fit together.

- `max_agents` controls the child worker pool (default 5). One hides the tool. Zero falls back to five workers in `subagent_worker_cap`. `max_subagents` (default 40) bounds the children.
- `max_total_agents` (default 20, zero disables the limiter) uses file locks in `~/.bs/runtime/slots` for local and private-peer LLM calls. The locks coordinate clients sharing one BS home. Different hosts can overload one Mac even if each stays below its own limit. See `src/agent/agent_subagent.c`, `src/agent/agent_turn.c` and `src/bs_agent.h`.
- Leave room for interactive turns across all clients. For example, on an otherwise idle ten-lane endpoint try `BS_MAX_AGENTS=8 BS_MAX_TOTAL_AGENTS=10 bscode`. Check p95 before increasing fan-out. Preserve an explicit local child route when a parent uses a different provider.

### 3. Configure the server for prefix and SSD caching

#### Splash on Apple Silicon (NVFP4 TTFT optimization)

For the 64 GiB M5 Pro use the [qwen4-mac agent profile](https://github.com/Balllvin/qwen4-mac/blob/main/scripts/serve-agents.sh). Check the existing process and `/status` before starting anything. Wait for active requests, restores and waiting clients to finish before a planned restart. Keep the old launch flags for rollback.

```sh
cd ~/src/qwen4-mac
export PATH="/opt/homebrew/bin:/usr/local/bin:$HOME/.local/bin:$PATH"
curl -fsS http://127.0.0.1:8097/status
# Only when the endpoint is stopped and the model is installed
scripts/serve-agents.sh
```

Keep NVFP4 KV, exact FP32 recurrent states, BF16 activations, fast weights, the installed adapter and DFlash2. The shared-host profile allows 16 lanes and caps the engine at 32 GiB and PLE at 512 MiB. Use `LANES=10` for smaller bursts if it performs better. This leaves headroom for the desktop and live lanes. Budget less for cache if macOS warns. A 48 GiB cap with 2 GiB PLE on a busy 64 GiB Mac allowed cache growth until requests serialized. The smaller budget can spill or queue more independent long contexts. Measure the workload before raising it.

Use a persistent SSD cache with its own quota. History spacing 4096 controls sparse historical writes and can cost more SSD traffic than 8192. It cannot guarantee a replay bound. A matching KV page needs an exact recurrent state. Monitor disk quota, daily writes, lost state, and restore errors. Never delete live cache files to recover throughput.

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

## Runtime behavior in v2.3.5

### Telemetry, output caps, and auto-continuation

`src/net/llm.c` always sends `"stream":true,"stream_options":{"include_usage":true}` on OpenAI-compatible calls and omits `max_tokens` caps on loopback and private LAN endpoints (`is_loopback_url`, `is_private_peer_url`). It also parses server TTFT, decode tok/s, and `cached_tokens` from SSE frames and breaks streaming repetition loops (`has_repetition_loop`). On length cutoffs, `agent_run_turn` (`src/agent/agent_turn.c`) automatically continues up to `auto_continue` (default `5`).

### Byte-stable prefix & `chat_search`

Keep `messages[0]`, the tool schema array, and skill ordering stable while a session is hot. Mode switching should keep the leading system message invariant, and skills should stay in deterministic order; changing active tools, toggling `--agents-skills` mid-run, or switching models forces a cold prefix. Use `subagent_model inherit` when the parent already targets the desired local model. With a remote parent, verify the fixed child model separately. Use the built-in `chat_search` tool (`src/agent/sessions_query.c`) to query prior turns or previous sessions by keyword instead of stuffing redundant logs into the context window.

### BS-1.0-Nano, SoloSpec, and `harness_mode`

`BS-1.0-Nano` is the local `3B-Based-Looper` / `3B-Based-Looper-QAD` model served with a SoloSpec speculative decoding adapter. When the server emits `stats.spec_accepted` and `stats.spec_proposed` in SSE frames (`src/net/llm.c`), `bscode` records them in `LiveStats` and displays `spec <pct>% (<accepted>/<proposed>)` in the TUI status bar whenever `spec_proposed > 0` (`tui_fmt_spec_stats` in `src/tui/tui_render.c`). On narrow terminals, the status bar drops leftmost metrics first so the model label and mode pill stay visible.

The `harness_mode` setting (`--harness-mode` or `bscode config set harness_mode <mode>`) selects how tools are exposed to the model:

| Mode | Tools JSON sent to the model | System prompt behavior |
| --- | --- | --- |
| `ptc` (default) | Core tools, enabled `web_*` / `subagent` / MCP tools, plus `run_code` | Short batching hint for multi-step `run_code` pipelines |
| `ptc-only` | `run_code` only (`[]` if `run_code` is disallowed) | Async Python `tools.<name>(...)` signature block built from `CORE_SCHEMAS` plus enabled `web_*`, `subagent`, and MCP tools (`builtin_tool_ptc_sdk` in `src/tools/tools_exec.c`) |
| `standard` | Core tools and enabled `web_*` / `subagent` / MCP tools, without `run_code` | Standard tool rules only |

`ptc-only` follows the DeepSeek-harness single-tool pattern so small models like `BS-1.0-Nano` pick from one tool schema (`run_code`) while calling every allowed tool through `await tools.<name>(...)` inside async Python 3. Keep `harness_mode` fixed within a session because changing the tool array or system prompt invalidates the prefix cache.

### Parallel subagents, viewer, and approvals

`bscode` runs multiple `subagent` tool calls in the same assistant turn in parallel (`bs_agent_run_subagent_batch` in `src/agent/agent_subagent.c`, bounded by `max_agents`, `max_subagents`, and depth `< 3`). Each subagent renders as its own stacked card in the transcript (`src/tui/tui_subagent.c`), and clicking any card or pressing `Enter` / `Ctrl+G` / `/subagent-view` opens a full-screen viewer with a clickable `[ <- Back ]` button and `[ < Prev ]` / `[ Next > ]` switching. Mode changes via `Shift+Tab`, `/always-approve`, `/mode`, or clicking the top bar mode indicator save `~/.bs/config.json` (`permission_mode`), so `always-approve` persists across sessions unless `--session` is passed.

### Background jobs and virtual display isolation

Press `Ctrl+B` during a foreground shell command (`src/tui/tui_input.c`) to adopt it into `src/tools/bgjobs.c` and inspect or wait on it with `/bg`, `bg_job`, or `timer`. Use `screen` (`src/tools/screen.c`) for GUI, browser, or TUI automation so headless virtual displays stay isolated from user workspaces (`user_tiles`).

### Compaction

Leave `compact_threshold` at its default `250000` tokens for Splash 262k contexts (`src/agent/agent_compact.c`); values `<= 100` remain interpreted as context-window percentages for smaller models. Hybrid compaction builds an instant C-forensic digest plus an `effort="low"` summary while keeping at least 6 trailing messages and intact `assistant.tool_calls`/`tool` pairs. Keep tool output concise with targeted searches rather than whole-file dumps so compaction fires less often and the warm SSD prefix stays valid.

## Verify a live run

1. Sample `/status` and `/metrics` before and after a burst. Check readiness, thermal state, `memory_governor.system_pressure`, `growth_allowed`, changes in `denied_reservations`, and `admission.waiting_memory`. A system warning can block starting lanes even with positive reported headroom. Keep the pressure checks enabled.
2. Compare deltas of `splash_scheduler_decode_bN_total` to the requested fan-out. Dominant B1 during an overlapping burst, a growing queue and refused starts indicate serialization. B1 alone during serial use is normal. Inspect queue time, prefill, output speed and end-to-end first token separately. Use the streaming usage frame's `metrics.request_latency` and measure client time to the first content or reasoning delta.
3. Look at uncached input per request and cache-hit tokens. A high aggregate hit rate can coexist with long queue waits. For misses, check prompt changes, `kv_without_state`, state evictions, disk quota and `splash_disk_written_last_day_bytes`. Keep shared instructions stable and put task-specific input last.
4. Run on the Mac from `~/src/qwen4-mac` when idle. Record batch widths, total generated tokens divided by wall time, median and p95 TTFT and other traffic. Use a new tag per cold run. Report warm and cold results separately.

```sh
python3 dev/benchmarks/serving/agent_burst.py --salt trial1
python3 dev/benchmarks/serving/agent_burst.py --salt trial2 --shared-lines 8000 --lines 18 --lanes 10 16 --rounds 3
python3 dev/benchmarks/serving/agent_burst.py --paired --details --salt edits1 --lines 160 --lanes 8 16 --rounds 6
```

The paired test primes two revisions at each width, then alternates same-prefix edits with fresh-salt controls. Change the salt each run. A short replay under 2,048 tokens can save a branch after at least 512 shared tokens beyond the restored state. Check for a hit on revision three. Tiny edits, long replays and one-off prompts have different costs. Watch disk writes and evictions because each extra exact state uses memory.

Compare aggregate `tok_s`, per-stream `stream_decode_median` after the first token batch, and `stream_wall_median` and `stream_wall_min` including queue and prefill. The 16-client paired trial on the M5 Pro with decode share 0.2 reused 800 of 854 tokens per edit. Median TTFT was 461 ms versus 4,581 ms cold. Decode was 34 versus 22 tok/s per stream. This measures less contention during repeated edits. Retest already-warm long prompts and single streams separately. See the [measurements](https://github.com/Balllvin/qwen4-mac/blob/main/docs/agent-serving.md).

For historical audits, scan each host's `~/.dsh/sessions/**/session*.jsonl*` including Zstandard files. Include child headers (`parentSession`, `origin`, `delegationDepth`). Resolve each assistant event's `data.message.source.model` with the latest selection as fallback. Deduplicate synced events by session ID, sequence and time. Separate model variants and count missing perf fields separately. Group `data.perf.ttftMs`, `totalMs`, `usage.inputTokens`, `cachedTokens` and `outputTokens` by role and uncached length. v2.3.5 tok/s includes prefill, and older entries may report decode only. Use metadata and synthetic prompts for benchmarking. Keep transcripts, identifiers and configuration out of public reports.
