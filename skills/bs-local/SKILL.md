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

In a repo checkout these are `src/*.ts`; in an installed package they are the
same files under `dist/*.js` (this skill ships inside the package, so the
files are on disk next to `skills/`).

| Concern | Code |
| --- | --- |
| Every `bscode config set` key, its kind and aliases | `src/config.ts` — `SETTINGS`; values land in `~/.bs/config.json` |
| Which keys a project file may carry | `src/config.ts` — `PROJECT_FIELDS`, `validProjectValue` (`<repo>/.bs/config.json`) |
| Env overrides (`BS_MAX_AGENTS`, `BS_KV_CACHE_TTL`, `BS_COMPACT_THRESHOLD`, ...) | `src/config.ts` — `effectiveConfig` |
| Provider presets and their base URLs | `src/providers.ts` — `PRESETS` (ollama 11434, lmstudio 1234) |
| The harness patch (`~/.bs/harness/bs.patch.yml`) | `src/harness.ts` — `buildPatch` / `writePatch` |
| Agent caps → `subagent.maxActiveSubagents` | `src/harness.ts` — `childAgentCap`, `soloAgent`, `DELEGATION_PLUGINS` |
| `/max-agents`, `/compact`, `/settings` in the TUI | `src/tui/App.tsx` — `COMMANDS` and its switch |
| KV-cache file expiry | `src/kvcache.ts` — `sweepKvCache` (hourly + at boot) |
| Compaction backend | harness plugin `compaction-basic` (`thresholdRatio` default 0.8, `headroomTokens` 65536, `auto`); BS maps `compact_threshold` onto `thresholdRatio` |
| The session log everything reads | `~/.bs/logs/`, harness patch at `~/.bs/harness/bs.patch.yml` |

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
shape in `src/config.ts` `ProviderConfig`. Verify with `bscode providers list`
and `bscode doctor`.

For tuned local coding with `bscode` (`Balllvin/BS`) and DeepSeek Harness PTC
mode (agent teamwork on or off):
- **Mini (`balllvin/BS-0.5-Mini`):** use [`balllvin/Inkling-2-Mini-MLX`](https://huggingface.co/balllvin/Inkling-2-Mini-MLX) (`--adapter balllvin/BS-0.5-Mini`) on Apple Silicon / MLX, or [`thinkingmachines/Inkling-2-Mini`](https://huggingface.co/thinkingmachines/Inkling-2-Mini) on non-MLX / NVIDIA hosts.
- **Tiny (`balllvin/BS-0.5-Tiny`):** use [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4-MLX) (`--adapter bs-0.5-tiny=balllvin/BS-0.5-Tiny`) on Apple Silicon / MLX, or [`balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4`](https://huggingface.co/balllvin/LFM3-1.7B-Abliterated-Arete-NVFP4) on NVIDIA Blackwell / non-MLX hosts.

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

Code: `max_agents`/`max_subagents` defs in `src/config.ts` `SETTINGS`; the cap
math in `src/harness.ts` `childAgentCap` and `soloAgent`; plugin disabling in
`buildPatch` (`DELEGATION_PLUGINS`); the TUI command at `src/tui/App.tsx`
`case '/max-agents'`.

### 3. Turn the server's prefix cache on

These knobs live on the model server, never in bscode — check the server's own
docs for current names and defaults before quoting them.

| Server | Knobs |
| --- | --- |
| Ollama | `OLLAMA_NUM_PARALLEL` (slots — match `max_agents` to it), `OLLAMA_KEEP_ALIVE` / `keep_alive` (keep the model loaded between turns), `OLLAMA_CONTEXT_LENGTH` / Modelfile `num_ctx` (sizes KV per slot), `OLLAMA_KV_CACHE_TYPE` (`q8_0` halves KV memory) |
| LM Studio | prompt caching (on by default), JIT/auto-evict off for the model you use, context length per model |
| llama.cpp `llama-server` | `--parallel N --ctx-size <ctx> --cont-batching --cache-reuse 256` (slots, TOTAL context split across all slots, prefix reuse); `--flash-attn` where supported |
| llama.cpp, persisted | `--slot-save-path ~/.bs/kv-cache` enables `POST /slots/{id}?action=save|restore` — writes KV state to SSD so a warmed prefix loads back instead of re-prefilling |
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

### 5. Offload to SSD, expire on a TTL

When a session will sit idle, park its KV state on disk instead of holding a
server slot — and let BS garbage-collect the files.

- Where: `~/.bs/kv-cache/` (`src/config.ts` `paths.kvCache`; created by
  `ensureHome`).
- Save (llama.cpp): `curl -X POST 'http://127.0.0.1:8080/slots/0?action=save' -H 'Content-Type: application/json' -d '{"filename": "bs-main.bin"}'`
  (one line — splitting it makes curl POST an empty body) when the session
  goes inactive — leaving for the day, switching models, before a restart.
- Restore: same call with `action=restore` before the next turn; the slot's
  prefix is back without a re-prefill.
- Expiry: `kv_cache_ttl` hours (default 12, `0` = keep forever) —
  `bscode config set kv_cache_ttl 24`. `src/kvcache.ts` `sweepKvCache` runs at
  boot and hourly and deletes files past the TTL, so stale context never
  lingers. Set `BS_KV_CACHE_TTL` for a one-off env override.
- Ollama/LM Studio have no save/restore API — there the offload story is just
  `keep_alive` keeping the model resident; the files never appear and nothing
  needs sweeping.

### 6. Fork or fresh child?

Both reuse the shared leading block (same system prompt and tools), so neither
is fully cold. A **fork** child additionally inherits the parent's transcript
through the last completed turn (the turn that spawned it is excluded, and a
first-turn fork has no history to inherit) — the warmest start, use it when
the child needs the conversation's context. A **spawned** child starts from
its own instructions on top of that same leading block — it pays to evaluate
only its own prompt, use it for standalone work. A child routed to a
*different model or server* is always cold: keep `subagent_model inherit`
locally. Routing lives in `src/subagents.ts` (`subagentPlan`); the harness
side is `buildPatch`'s `tool-subagent`/`tool-subagent-fork` entries.

### 7. Compaction, fast and reliable

`/compact` (and the automatic pass at ~80% of the window) goes through
`Harness.command` (`src/harness.ts`) to the harness `compaction-basic` plugin
(`src/harness.ts` `buildPatch`; config keys `thresholdRatio`,
`headroomTokens`, `auto`). On a local model:

- Set `compact_threshold` to 60–65 (`bscode config set compact_threshold 60`,
  `BS_COMPACT_THRESHOLD`): compaction is a fresh request over the whole
  transcript, so run it early — the shared prefix is still in the server's KV
  and the summary re-prefills only the tail. At 80%+ on a long session it
  re-evaluates nearly everything, cold. The percentage applies after the
  backend reserves its headroom (~65K tokens), so on a window under ~70K
  automatic compaction cannot trigger — register the model with a larger
  `context_window` or compact by hand with `/compact`.
- Keep tool output small before it hits the transcript: the
  `tool-result-pruner` plugin already folds results over ~8 KB; targeted
  greps keep more of the window verbatim so compaction fires less often.
- `headroomTokens`/`auto` are not exposed by BS yet — set them by hand-editing
  `~/.bs/harness/bs.patch.yml` only to test (BS regenerates it on boot), or
  leave the defaults.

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
   hits if the model stayed loaded; a saved slot (`~/.bs/kv-cache`) restores it
   if not.

## Check

- Watch the server log: llama.cpp reports prompt-eval counts, Ollama reports
  prompt-eval counts and time. A follow-up turn should evaluate only the new
  tail, not the whole transcript.
- One cold turn is expected after a change to the stable region (model, mode
  that restarts the backend, tool set, skill load); then hits return.
- Every turn re-evaluating the full prompt means either something in the
  stable region changed, or the server evicted the slot because more agents
  were live than it serves — lower `max_agents` or raise the server's slots.
