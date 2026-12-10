# Changelog

## v2.2.1

Major C11 modularization, `2x+` core & TUI speedups, exact `250000`-token hybrid compaction, and built-in `chat_search`:

- **Modular C11 consolidation (`<= 500` lines/file, `42` `src/` files, `2` headers, `0` Swift)**: Consolidated 19 headers into [src/bs.h](src/bs.h) and [src/bs_agent.h](src/bs_agent.h) and folded 74 source files down to 42 cohesive modules (`>= 33%` fewer files overall and `>= 50%` fewer added files vs `v2.1.2`), compiled with `-O3 -flto` into a single `780K` native binary.
- **`2x–12x` faster core paths, rendering & test suite**: Optimized JSON parsing and escaping (`2.0x–3.5x`), `bs_fast_memmem_ci` search (`11x+`), `O(1)` incremental `history_bytes` tracking, pooled HTTP/SSE connections, parallel read-only tool batching, uncached Markdown layout + `Entry.cached_md` transcript caching (`2.0x`), and a single LTO test binary (`3.5x` faster `make test`).
- **Exact `250000`-token hybrid compaction**: Raised default `compactThreshold` from `85` to exact `250000` tokens (values `<= 100` continue to act as context percentages) and switched auto-compaction to a fast C-forensic digest + `effort="low"` summary that always preserves `>= 6` trailing messages and keeps `assistant.tool_calls`/`tool` pairs intact.
- **Built-in `chat_search` tool**: Searches the active `.jsonl` log, unsaved in-memory tail, previous project chats, or all saved sessions across projects; available directly to the main model, subagents, and `run_code` PTC scripts.

## v2.2.0

Background virtual screen isolation (`screen`), approval-gated 5-tile desktop controls (`user_tiles`), accurate cache/context/tok/s telemetry, background jobs (`Ctrl+B`, `bg_job`, `timer`), TUI Markdown rendering, queue error safety with inline `[Edit]`/`[Cancel]`, and modular C11 architecture (`<= 500` lines per source file):

- **Background virtual screens (`screen`) & strict 5-tile separation (`user_tiles`)**: Runs AI GUI sessions strictly in the background (headless `sway` + `grim` + `wtype` on Linux; pure C11 via `cua-driver` PID/AX on macOS) with configurable `idle_timeout_sec` (default 120s) and `max_lifetime_sec` (default 900s) auto-shutdown, zero cursor/focus stealing, and automatic multimodal screenshot injection; `user_tiles` enforces `force_approval` for any user workspace 1-5 action.
- **Accurate cache, context, and tok/s telemetry**: Sends `stream_options.include_usage: true` for local/private endpoints, parses `timings.{prompt_n,predicted_n,cache_n}` and `usage.prompt_tokens_details.cached_tokens`, preserves cache/prompt totals across streaming deltas, and displays session average `tok/s` on the prompt bottom border.
- **Background jobs (`Ctrl+B`), `bash.background`, `bg_job`, and `timer`**: Press `Ctrl+B` mid-command to adopt a running shell process into background job tracking without blocking the turn, plus non-blocking `timer` wakeups (`cancel` / `wait` / `list` / `output`).
- **TUI Markdown, Thinking, Queue & Crash-Proof Self-Healing Recovery**: Parses and renders Markdown headings, bold/italic/code, tables, lists, and blockquotes in assistant replies; expands thinking by default (`Ctrl+E` toggle, persisted & restored on `/resume`); collapses tool calls cleanly; renders visible `[Edit]`/`[Cancel]` controls and persists `session/queue` + failed-turn errors on `/resume` and `bscode sessions show`; auto-compacts at `compactThreshold=85` (with reactive compact retry on `LLM_CONTEXT_EXCEEDED`); validates/repairs UTF-8 in JSON payloads and handles image/binary `read` calls safely; automatically sanitizes history and recovers from transient/schema/loop errors without killing active threads; and fixes clipboard fd leaks plus WebP/GIF/text paste fallback.
- **Parallel Subagent Execution, Stacked Live Cards & Full-Screen Viewer (`MODAL_SUBAGENT`)**: Multi-subagent tool calls in one turn execute concurrently via `pthread` workers (`agent_subagent.c`), stream live status/thinking/tool events, record `parentSession` in child zstd logs, and render as separate stacked transcript cards (`tui_subagent.c`); clicking a card, pressing `Enter`/`o` in chat, or pressing `Ctrl+G` (`/subagent-view`) opens a full-screen viewer with a clickable `[ <- Back ]` button and `[ < Prev ]`/`[ Next > ]` switching.
- **Persistent Permission Modes & Cache-Stable Prefix**: Switching permission modes (`Shift+Tab`, top-bar click, `/always-approve`, `/mode`, `/plan`, `/ask`, `/auto`, `/dont-ask`) persists `"mode"` in `~/.bs/config.json` across restarts unless `--session` is passed; keeps `messages[0]` constant across mode switches and sorts skills alphabetically to prevent KV prefix cache invalidation (`bs-local` updated for Splash persistent SSD cache tuning).

## v2.1.2

Multimodal image & PDF input, X-High reasoning, live localhost capability discovery, empty-directory Dashboard/resume support, and `peerd-tls` proxy auth:

- **Image & PDF attachments (`/image`, `/pdf`, `/attach`, `--pdf`, `--file`)**: Supports PNG/JPEG/GIF/WebP images (up to 32 MB) and `%PDF-` documents (up to 64 MB, up to 64 CLI attachments), emitting OpenAI `file` (`data:application/pdf;base64,...`) and Anthropic `document` blocks with clean `[img]`/`[pdf]`/`[att]` status indicators.
- **X-High reasoning & interleaved tool reasoning**: Added `xhigh` (`x-high` / `extra-high` aliases) reasoning effort and preserved `reasoning_content` across assistant tool-call turns.
- **Live localhost capability & wired model ID discovery**: Probes loopback `/v1/models` (30s TTL cache) for `context_length` / `max_model_len`, `vision`, `input_modalities` (`image`, `pdf`, `file`), `reasoning.efforts`, and advertised wire model IDs (`resolve_local_wire_model`).
- **Empty-directory Dashboard & `/resume` + TUI interaction fixes**: Dashboard and `/resume` show helpful cross-folder / new-session options even when no chats exist in the current directory (`session_find` cross-project title lookup, `Resume in current folder` hidden when empty), plus clean prompt box cursor/Up-Down/Option-word/mouse editing and bracketed-paste attachment handling.
- **`peerd-tls` remote model proxy fixes**: Passes paired peer Bearer tokens through `/v1/proxy/{port}`, raises proxy body limit to 128 MB for multimodal requests, skips local loopback capability probing on tunneled peer providers, and updates existing provider entries cleanly on `peers import --force`.

## v2.1.1

TUI model search, unified option dropdowns, direct mode cycling, localhost `balllvin/` naming, and visual polish:

- **Live model search & unified option dropdowns**: `/model`, `/subagents`, `/fallback`, `/effort`, `/subagent-effort`, `/mode`, `/provider`, `/variant`, `/max-agents`, `/docs`, `/mouse`, `/sync`, and `/image` (plus aliases) now open live filterable dropdowns across curated models, cached OpenRouter catalog, `openrouterModels`, and custom providers. Pressing `Tab` or partial `Enter` fills the command and opens its options, and picker modals support live type-to-filter search.
- **Direct `Shift+Tab` mode cycling**: Cycles directly through `ask -> plan -> auto -> always-approve -> ask` without confirmation popups.
- **Model-aware effort validation**: `/subagent-effort` and `/effort` inspect the active target model's supported reasoning levels (including `"off"`/`"none"` on custom providers), list only valid levels, and reject unsupported choices with the supported list.
- **Localhost `balllvin/<MODEL_NAME>` display & routing**: Localhost provider models display and filter as `balllvin/<MODEL_NAME>` across the status bar, welcome card, prompt badge, pickers, and notices while preserving the underlying provider/wire model ID and refreshing routes on provider switches.
- **Explicit setting feedback & visual polish**: Setting commands report the resulting effective value and scope (e.g. `max_agents -> 4`, `max_agents -> off (0)`), `agents <N>` shows in the status bar when set, `max_agents` is editable in `/settings`, boxes inherit terminal-default backgrounds cleanly, selection highlights span the full inner width, small picker modals auto-size to their items, and prompt wrapping matches cursor coordinates 1:1.

## v2.1.0

Pure C11 rewrite of `bscode` & `bscode peerd`: cuts codebase by >52%, shrinks the compiled binary by >15x, eliminates multi-GB build/runtime artifacts, and slashes resident/idle RAM and `peerd` memory by ~10x while maintaining 100% DSH v4 session, config, CLI, TUI, and pinned-TLS peer mesh parity.

- **Pure C11 codebase (`12,112` lines, down 52.1% from `25,272` Rust lines)**: Single-dependency native build linking only `libc`/`libm`/`libpthread`/`libdl`, with zero Cargo/crate tree (`< 5 MB` repo vs `2.8 GB` Linux / `2.0 GB` Mac).
- **16x smaller binary (`392 KB` Linux x86_64 vs `6.14 MB` v2.0.0)**: Compiled with `-Os -flto` and dead-section stripping.
- **Lazy `dlopen` TLS & Zstd + 0 Hz idle TUI**: OpenSSL 3 (`libssl`/`libcrypto`) and `libzstd` load only when HTTPS/TLS or compressed sessions are accessed; direct ANSI/VT100 `poll(2)` TUI uses **1 thread** and **~748 KB PSS / ~368 KB RssAnon** at idle (down from 15 threads / 5,742 KB PSS / 1,616 KB RssAnon).
- **O(K) stat-first session listing & single-threaded `peerd`**: `bscode sessions` inspects file mtimes via a bounded min-heap and decompresses only Frame 0 of top candidates (cutting 40k-session listing from 482.6 MB to single-digit MB on macOS); `peerd` runs in **1 thread** with non-blocking TLS handshakes and **1,488 KB `VmData`** (17.8x lower than v2.0.0's `26,548 KB`).

## v2.0.0

Native Rust rewrite (`bscode`) + resident pinned-TLS 1.3 cross-computer daemon (`bscode peerd`): eliminates Node.js, TypeScript runtime, and external agent harness overhead for >10x lower RAM, >50x smaller disk footprint, and single-digit-millisecond CLI & LAN mesh latency.

- **Single native Rust binary (`~6 MB`, zero `node_modules`)**: Replaced the `1.3 GB` / `98,686`-file Node runtime and external harness stack with a single statically LTO-linked binary using native `hyper`+`rustls`+`zstd`+`ratatui`. Peak live LFM3 coding turn RAM drops from `410 MB` to `< 30 MB`, and cold startup drops from `~1.7 s` to `< 25 ms`.
- **Ultra-fast pinned-TLS peer mesh (`bscode peerd` & `peers daemon install|pair`)**: Direct HTTP/2+TLS 1.3 over LAN with SHA-256 certificate pinning, `TCP_NODELAY`, zero-copy streaming `/v1/proxy/{port}`, in-memory mtime-cached DSH v4 inventory, and single-batch binary session pull/push — cutting cross-computer `peers status`, `sync`, and model first-token overhead to milliseconds while falling back transparently to multiplexed `ControlMaster` SSH whenever needed.
- **Full feature & compatibility parity**: Keeps 100% compatibility with `~/.bs/config.json`, `~/.bs/keys.json`, DSH v4 multi-frame zstd session logs, `shell-guard`, `bwrap`/`sandbox-exec` hidden-path sandboxing, MCP stdio/HTTP servers, lazy Python `run_code` (PTC), subagents, all CLI flags, and all TUI slash commands.

## v1.2.0

Cross-computer release connecting remote GPU model servers, API providers/keys, and bidirectional DSH/BS sessions across machines and operating systems.

- **Cross-computer peers & SSH GPU model tunnels**: Added `bscode peers` (`add`, `remove`, `status`, `import`, `sync`) and TUI `/peers`. Remote GPU inference servers on a peer laptop or workstation are imported with automatic loopback SSH tunnels (`--ssh-tunnel <host:port>`, `peers import --local`), primary/fallback SSH host failover, and clean teardown on exit.
- **Bidirectional cross-OS DSH/BS chat sync**: Added `bscode sync` (and TUI `/sync` + automatic post-turn/exit sync when `--auto-sync` is enabled). Remaps project paths and rewrites zstd multi-frame session headers safely across macOS/Linux (`mapPeerPath`, `reanchorSessionCwd`), merges custom session titles, pulls missing sessions on `--resume`, and registers stub compatibility adapters (`resumeCompatConfig`) when continuing a session started on a peer's provider or reasoning profile.
- **Cross-machine API provider & key import**: `bscode peers import --api [--with-key]` imports API provider presets, OpenRouter model entries, and encrypted keys over SSH, with header redaction in `settingsView` and expanded `bs-bridge` path protection for peer sync state and DSH credentials.
- **Private-peer/LAN telemetry & recovery**: Extended local optimizations (`isPrivatePeerUrl`) to LAN/Tailscale/`.local` peers and added BrainSpa SSE `stats` parsing (`ttft_s`, reused/decode tokens, tok/s, speculative accept ratio).
- **Linux & npm 12 installer compatibility**: Updated `install.sh`, `src/install.ts`, and `scripts/release.mjs` for npm 12 `pack --json` / shrinkwrap `npm ci` behavior and Linux non-CoW `cp` reflink fallbacks.

## v1.1.0

Private release optimizing local inference speed, SSD prefix caching, live telemetry, and automatic recovery.

- **Instant live stats (TTFT, TPS, cache hit %, context)**: Loopback fetch hook streams live TTFT on first token, rolling TPS, and exact prefix cache hit % to the TUI header and running task line immediately instead of waiting for step/turn completion.
- **Persistent SSD prefix cache with 24h TTL**: Default `kv_cache_ttl` raised to 24h; `sweepKvCache` sweeps both `~/.bs/kv-cache` (llama.cpp slots) and `~/.bs/kv-cache-splash` (Splash persistent hybrid KV+GDN cache), plus automatic opt-in llama.cpp slot save/restore.
- **No artificial 32k local output caps & false-positive compaction fix**: In-memory loader patches fix `dsh-token-meter` so real server token counts are never overridden by inflated `chars/4` estimates, and uncap local loopback `max_tokens`/`max_completion_tokens` in `pi-ai` and `fetch`.
- **Smart auto-recovery & repetition-loop breaker**: Streaming repetition-loop detector breaks runaway `<think>` loops cleanly and `Harness.send` automatically continues (`auto_continue`, default `5`) on output cutoffs and transient local server interruptions.
- **Visible reasoning by default**: TUI initializes `showThinking` from `show_thinking_blocks` config (default `true`).
- **Local provider ergonomics**: Ported `--max-agents`, per-provider `contextWindows`/`maxTokens`, loopback `noKey`, `working_directory` tool alias, and updated `bs-local` skill for Splash + SSD prefix persistence.

## v1.0.0

Initial public release of BS (`bscode`).

- **Fullscreen TUI & headless CLI**: TypeScript/Ink terminal UI with mouse
  scrolling, block folding, pinned active prompt, queued follow-ups, image
  attachments (`@path`, clipboard `Ctrl+V`, `-i`), session dashboard, and
  `plain` / `json` / `streaming-json` headless modes.
- **Bring-your-own-key providers**: Works out of the box with a single
  OpenRouter key (including free models and automatic fallback) or any
  OpenAI-compatible / local inference server (`ollama`, `lmstudio`, custom URLs)
  with explicit vision and reasoning-effort configuration.
- **DeepSeek Harness backend (`@deepseek-ai/dsh` `0.2.2-rc.5`)**: Stock PTC and
  agent teamwork support, configurable `max_subagents` and `max_agents`,
  `kv_cache_ttl` sweep, and `compact_threshold`.
- **Sandboxing & secret protection**: `plan`, `ask`, `auto`, `dont-ask`, and
  `always-approve` permission modes (plus explicit CLI flags `--yolo`,
  `--always-approve`, `--dangerously-skip-permissions`, and
  `--permission-mode always-approve`); private bridge pipe keeping keys out of
  tool environments; hidden credential paths; recursive destructive shell
  command guard.
- **Reproducible, verified distribution**: `install.sh` and `bscode update`
  verify `SHA256SUMS`, install exact dependencies from `npm-shrinkwrap.json`
  with `--ignore-scripts`, clone/delta-update `node_modules`, and audit
  installed files against the release manifest (`bscode update --verify`).
