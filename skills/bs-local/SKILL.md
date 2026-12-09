---
name: bs-local
description: 'Use when bringing up or running a local model in bscode (Ollama, LM Studio, llama.cpp, vLLM, or a custom OpenAI-compatible base URL). Owns the whole bring-up: registering the provider, sizing how many agents may run at once from RAM/VRAM, turning on prefix/KV caching on the server, warming the prefix, and offloading KV cache to SSD on a TTL. Load it when the user adds a local model or provider, asks about cache hit rate, prefix caching, KV cache, slot save/restore, TTFT, slow first token, parallel agents, OLLAMA_NUM_PARALLEL, llama-server flags, or max_agents/max_subagents/kv_cache_ttl/compact_threshold. Triggers: /bs-local, "local model", "cache hit", "prefix cache", "prompt cache", "KV cache", "Ollama", "LM Studio", "llama.cpp", "vLLM", "parallel agents".'
---

# BS local

Bring a local model up in bscode so it runs well: provider registered, a safe
number of parallel agents, the server's prefix cache on, the prefix warmed and
persisted to SSD, KV-cache files expiring on a TTL, and compaction set to fire
while the cache is still hot. Every step names the code that implements it so
the wiring can be checked, not guessed.

## Where things live

In a repo checkout these live in `src/*.c` and `src/bs.h` (built into the native
`bscode` binary via `Makefile`).

| Concern | Code |
| --- | --- |
| Every `bscode config set` key, its kind and aliases | `src/config.c` — `CFG_FIELDS`; values land in `~/.bs/config.json` |
| Env overrides (`BS_MAX_AGENTS`, `BS_KV_CACHE_TTL`, `BS_COMPACT_THRESHOLD`, ...) | `src/config.c` — `config_apply_env` |
| Provider presets and their base URLs | `src/config.c` — `PRESETS` (ollama 11434, lmstudio 1234) |
| Agent caps (`max_agents` / `max_subagents`) | `src/agent.c` (`run_subagent_tool`) |
| `/max-agents`, `/compact`, `/settings` in the TUI | `src/tui.c` — slash command dispatch |
| KV-cache file expiry | `src/config.c` — `sweep_kv_cache` (over `~/.bs/kv-cache` and `~/.bs/kv-cache-splash`) |
| Local loopback & private-peer optimizer (live TTFT/TPS/cache stats, repetition-loop breaker) | `src/llm.c` (`is_loopback_url`, `is_private_peer_url`, `has_repetition_loop`) |
| Smart auto-continuation, compaction & local transient-error recovery | `src/agent.c` — `AgentSession` (`auto_continue`, `compact_threshold`, `agent_compact`) |
| The session log everything reads | `~/.dsh/sessions/` (DSH v4 multi-frame zstd logs) and `~/.bs/logs/` |

## Why hits matter

The servers here are stateless: every turn resends the system prompt, the tool
definitions, and the whole transcript. The engine keeps the last request's KV
state and reuses it when the new prompt shares a leading token prefix. On a
hit, a turn evaluates only the appended tail; on a miss, every earlier token is
re-evaluated — seconds of prefill per turn on your own GPU or CPU. bscode
already keeps the structural part right (one fixed system prompt and tool set,
append-only transcript, fork delegation with a byte-identical prefix). This
skill is the setup and the discipline around it.

## Bring-up

Do these once per model server, in order.

### 1. Register the provider

```sh
bscode providers add ollama        # preset, http://127.0.0.1:11434/v1, no key
bscode providers add lmstudio      # preset, http://127.0.0.1:1234/v1, no key
bscode providers add llama --base-url http://127.0.0.1:8080/v1 --models <id> --no-key
bscode providers add <name> --base-url http://<host>:<port>/v1 --models <id[,id]> --no-key
bscode config set provider <name> && bscode config set default_model <id>
```

`providers add` lists the endpoint's `/models` when it can; pick real ids from
that list, not memory. The result lands in `~/.bs/config.json` under
`providers.<name>` (`baseURL`, `models`, `vision`, `reasoning`, `noKey`) —
shape in `src/bs.h` `ProviderConfig`. Verify with `bscode providers list`
and `bscode doctor`.

For tuned local coding with `bscode` (`Balllvin/BS`) PTC mode (agent teamwork on
or off):
- **Qwen4-35B-NVFP4 (`balllvin/Qwen4-35B-NVFP4`, recommended):** download with its bundled coding/agent adapters (`adapters/peft` for [`Balllvin/qwen4-mac`](https://github.com/Balllvin/qwen4-mac) / `vLLM`, `adapters/mlx` for MLX) and `dflash2` drafter: `huggingface-cli download balllvin/Qwen4-35B-NVFP4 --local-dir ~/models/Qwen4-35B-NVFP4`.
- **BS-1.0-Tiny (`balllvin/BS-1.0-Tiny-NVFP4`):** pure `W4A16_NVFP4` (`1.83 GB`, `256K` ctx) + bundled `bscode_lora/` subfolder for NVIDIA / `vLLM` (`--enable-lora --max-lora-rank 32 --lora-modules bscode=./BS-1.0-Tiny-NVFP4/bscode_lora --reasoning-parser qwen3`).
- **BS-0.5-Mini (`balllvin/BS-0.5-Mini`):** use [`Balllvin/inkling-mac`](https://github.com/Balllvin/inkling-mac) (`inkling-mlx serve --model thinkingmachines/Inkling-2-Mini --adapter balllvin/BS-0.5-Mini`) or [`balllvin/Inkling-2-Mini-MLX`](https://huggingface.co/balllvin/Inkling-2-Mini-MLX) on Apple Silicon, or [`thinkingmachines/Inkling-2-Mini`](https://huggingface.co/thinkingmachines/Inkling-2-Mini) on non-MLX / NVIDIA hosts.
- **BS-0.5-Tiny (`balllvin/BS-0.5-Tiny`):** use [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX) (`--adapter bs-0.5-tiny=balllvin/BS-0.5-Tiny`) on Apple Silicon / MLX, or [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4) on NVIDIA Blackwell / non-MLX hosts.
- **Additional local models:** **Flint** ([`Flint-abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4-MLX) / [`GGUF`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4-GGUF) / [`NVFP4`](https://huggingface.co/balllvin/Flint-abliterated-Arete-NVFP4)), **Dory 1.0 4B** ([`Dory1.0-4B-abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/Dory1.0-4B-abliterated-Arete-NVFP4-MLX) via [`Balllvin/brainspa-mlx`](https://github.com/Balllvin/brainspa-mlx) or [`NVFP4`](https://huggingface.co/balllvin/Dory1.0-4B-abliterated-Arete-NVFP4)), **SenseNova-Loop-9B** ([`SenseNova-Loop-9B-abliterated-arete-NVFP4-MLX`](https://huggingface.co/balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4-MLX) / [`NVFP4`](https://huggingface.co/balllvin/SenseNova-Loop-9B-abliterated-arete-NVFP4)), and **Qwen3.8-27B** ([`Qwen3.8-27B-NVFP4-MLX`](https://huggingface.co/balllvin/Qwen3.8-27B-NVFP4-MLX)).

### 2. Size the parallel agents

Ask the user if they gave a number; set it and move on. If they did not,
compute a safe `max_agents` instead of guessing:

- `budget` = RAM or VRAM the user will spare (rule of thumb: about 60% of
  total, e.g. ~40 GB out of 64 — leave the OS and other apps headroom).
- `model` = the model's resident size (`ollama show`, the file size, or the
  server's log line when it loads).
- `kv` = KV cache per agent slot ≈ context length × per-token KV for the model
  (the server's log or docs say it; as a rough example, half a million tokens
  of context can be ~5 GB — check, do not trust the example).
- `slots = floor((budget - model) / kv)`, then `max_agents = min(slots, the
  server's parallel-slot count)`. Never let `max_agents` exceed the slots the
  server actually serves: past that, requests queue or KV state is evicted and
  the whole prefix is re-prefilled. If `slots` comes out under 1 the budget
  does not fit even one agent — tell the user instead of writing `max_agents
  0`, which means "no cap", not "nothing fits".
- Set it with `/max-agents N` in the TUI or `bscode config set max_agents N`
  (`N` counts the main agent: children get `N - 1`). `1` removes the
  delegation tools entirely. `max_subagents` still caps children on its own;
  the lower of the two wins.

Code: `max_agents`/`max_subagents` defs in `src/config.c` `CFG_FIELDS`; the cap
check in `src/agent.c` (`run_subagent_tool`); the TUI command in `src/tui.c`.

### 3. Turn the server's prefix cache on

These knobs live on the model server, never in bscode — check the server's own
docs for current names and defaults before quoting them.

| Server | Knobs |
| --- | --- |
| **`qwen4-mac` (`Balllvin/qwen4-mac`, Qwen4-35B-NVFP4 on Apple Silicon)** | `--lora-adapter ~/models/Qwen4-35B-NVFP4/adapters/peft --draft-model ~/models/Qwen4-35B-NVFP4/dflash2 --kv-format nvfp4 --max-context 262144 --max-concurrent-requests 5 --state-format fp32 --cached-states exact` |
| **Splash (`Balllvin/splash` / `incoai/splash`, recommended on Apple Silicon)** | `--kv-format bf16 --state-format fp32 --cached-states exact --activations bf16 --ple-memory auto --persistent-cache --cache-dir ~/.bs/kv-cache-splash --max-cache-disk 32G --max-concurrent-requests 8` — native Metal 4 NAX + DFlash2 + automatic SSD hybrid KV/recurrent prefix persistence across sessions and restarts |
| **`inkling-mac` (`Balllvin/inkling-mac`, Inkling-2-Mini on Apple Silicon)** | `inkling-mlx serve --model thinkingmachines/Inkling-2-Mini --adapter balllvin/BS-0.5-Mini --port 8095` — native Metal 4 + ANE + MTP drafter (pass `--skip-build` on M1–M4 or `--no-mtp --cache-limit-gb 2.0` on 32 GB Macs) |
| **`brainspa-mlx` (`Balllvin/brainspa-mlx`, Dory 1.0 4B on Apple Silicon)** | `uv run brainspa-mlx serve --model balllvin/Dory1.0-4B-abliterated-Arete-NVFP4-MLX --port 8080` — keeps `--prompt-cache-bytes` (4 GB default) warm; set `max_tokens` high so looped reasoning completes |
| **`colab-portal` (`Balllvin/colab-portal`, remote Colab GPU)** | `colab-portal serve <model> [--adapter <lora>] --gpu L4 --bscode` — tunnels a Colab `vLLM` / `Transformers` server to `127.0.0.1:8000` over encrypted OpenSSH |
| Ollama | `OLLAMA_NUM_PARALLEL` (slots — match `max_agents` to it), `OLLAMA_KEEP_ALIVE` / `keep_alive` (keep the model loaded between turns), `OLLAMA_CONTEXT_LENGTH` / Modelfile `num_ctx` (sizes KV per slot), `OLLAMA_KV_CACHE_TYPE` (`q8_0` halves KV memory) |
| LM Studio | prompt caching (on by default), JIT/auto-evict off for the model you use, context length per model |
| llama.cpp `llama-server` | `--parallel N --ctx-size <ctx> --cont-batching --cache-reuse 256` (slots, TOTAL context split across all slots, prefix reuse); `--flash-attn` where supported; set `--cache-ram` >= 8192 for 100k+ contexts |
| llama.cpp, persisted | `--slot-save-path ~/.bs/kv-cache` — keeps warmed slots on SSD across restarts |
| vLLM | `--enable-prefix-caching` (default on in v1), `--max-num-seqs` |

A launch line that gives both reuse and SSD offload:

```sh
llama-server -m <model>.gguf --port 8080 \
  --parallel 4 --ctx-size 131072 --cont-batching --cache-reuse 256 \
  --slot-save-path ~/.bs/kv-cache
# --ctx-size is the TOTAL window shared by the slots: 131072 / 4 = 32768 per slot.
```

### 4. Warm the prefix

Right after bring-up, send one cheap throwaway prompt ("reply with ok"). That
evaluates the shared system-prompt + tool prefix once and holds it in the
server's KV state; every later turn — in this session and in children that
share the prefix — skips that prefill, which is most of the time-to-first-token
on a local model. Resuming a session replays the same prefix and hits the same
state.

### 5. Persistent SSD prefix cache & 24h TTL expiry

When you pause or switch away from a task and later tell BS to continue, the
prefix cache (KV pages + recurrent DeltaNet states) stays on SSD so continuation
reloads in milliseconds instead of re-prefilling the entire conversation — and
BS garbage-collects expired cache files automatically.

- **Splash (automatic):** pass `--persistent-cache --cache-dir ~/.bs/kv-cache-splash --max-cache-disk 32G`.
  Splash automatically checkpoints prefix KV pages and exact FP32 recurrent states
  to SSD and restores them on any matching continuation prompt, even after a full
  server restart (sub-second TTFT on 64k–128k+ contexts).
- **24-hour TTL expiry:** `kv_cache_ttl` defaults to **24 hours** (`0` = keep
  forever) — configure via `bscode config set kv_cache_ttl 24` or `BS_KV_CACHE_TTL`.
  `src/config.c` `sweep_kv_cache` removes files in both `~/.bs/kv-cache` and
  `~/.bs/kv-cache-splash` untouched for longer than the TTL.
- **Automatic recovery & uncapped local output:** BS leaves local/private-peer
  output limits uncapped (`src/llm.c`, `src/agent.c`), breaks genuine
  streaming repetition loops cleanly (`has_repetition_loop`), and automatically
  continues (`auto_continue`, default `5`) on output cutoffs or transient local
  server drops without requiring a manual `"continue"`.

### 6. Fork or fresh child?

Both reuse the shared leading block (same system prompt and tools), so neither
is fully cold. A **fork** child additionally inherits the parent's transcript
through the last completed turn (the turn that spawned it is excluded, and a
first-turn fork has no history to inherit) — the warmest start, use it when
the child needs the conversation's context. A **spawned** child starts from
its own instructions on top of that same leading block — it pays to evaluate
only its own prompt, use it for standalone work. A child routed to a
*different model or server* is always cold: keep `subagent_model inherit`
locally. Routing lives in `src/agent.c` (`run_subagent_tool`).

### 7. Compaction, fast and reliable

`/compact` (and the automatic pass at `compact_threshold`, default ~80% of the
window) runs in `agent_compact` (`src/agent.c`). On a local model:

- With Splash + 262k context + SSD prefix cache, set `compact_threshold` to
  **80–85** (`bscode config set compact_threshold 85`) rather than 60, so long
  tasks stay on their warm SSD prefix without premature history rewrites. BS
  tracks exact server-reported prompt and cached token usage directly from SSE
  responses (`src/llm.c`).
- Keep tool output small before it hits the transcript: targeted greps keep more
  of the window verbatim so compaction fires less often.

## Rules while running

1. **Append only.** Earlier turns are the cache. Do not restart, compact, or
   rewrite history to save tokens unless the context is actually full — a
   rewritten prefix is cold. Compaction that folds old turns into the system
   block keeps the prefix stable; a shifted left edge is a miss.
2. **Deterministic order.** Parallel tool calls in a fixed order (reads in
   path order); stable argument field order. Batch independent reads and greps
   into one turn — every extra turn is one more chance of a miss.
3. **Stay on one model.** A `/model` switch or a fallback to another model is
   a cold prefix and maybe a model swap that evicts the loaded one.
4. **Keep context lean.** When the window fills, truncation or compaction
   shifts the prefix. Prefer targeted greps over whole-file dumps; keep
   answers short — generated tokens are never cached, they only grow the next
   prefix.
5. **Resume, don't restart.** A resumed session replays the same prefix and
   hits if the model stayed loaded; a saved cache restores it if not.

## Check

- Watch the server log: llama.cpp reports prompt-eval counts, Ollama reports
  prompt-eval counts and time. A follow-up turn should evaluate only the new
  tail, not the whole transcript.
- One cold turn is expected after a change to the stable region (model, mode
  that restarts the backend, tool set, skill load); then hits return.
- Every turn re-evaluating the full prompt means either something in the
  stable region changed, or the server evicted the slot because more agents
  were live than it serves — lower `max_agents` or raise the server's slots.
