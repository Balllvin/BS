# Changelog

## v2.0.0

Native Rust rewrite (`bscode`) + resident pinned-TLS 1.3 cross-computer daemon (`bscode peerd`): eliminates Node.js, TypeScript runtime, and external agent harness overhead for >10x lower RAM, >50x smaller disk footprint, and single-digit-millisecond CLI & LAN mesh latency.

- **Single native Rust binary (`~6 MB`, zero `node_modules`)**: Replaced the `1.3 GB` / `98,686`-file Node runtime and external harness stack with a single statically LTO-linked binary using native `hyper`+`rustls`+`zstd`+`ratatui`. Peak live coding turn RAM drops from `410 MB` to `< 30 MB`, and cold startup drops from `~1.7 s` to `< 25 ms`.
- **Ultra-fast pinned-TLS peer mesh (`bscode peerd` & `peers daemon install|pair`)**: Direct HTTP/2+TLS 1.3 over LAN with SHA-256 certificate pinning, `TCP_NODELAY`, zero-copy streaming `/v1/proxy/{port}`, in-memory mtime-cached DSH v4 inventory, and single-batch binary session pull/push — cutting cross-computer `peers status`, `sync`, and model first-token overhead to milliseconds while falling back transparently to multiplexed `ControlMaster` SSH whenever needed.
- **Full feature & compatibility parity**: Keeps 100% compatibility with `~/.bs/config.json`, `~/.bs/keys.json`, DSH v4 multi-frame zstd session logs, `shell-guard`, `bwrap`/`sandbox-exec` hidden-path sandboxing, MCP stdio/HTTP servers, lazy Python `run_code` (PTC), subagents, all CLI flags, and all TUI slash commands.

## v1.2.0

Cross-computer release connecting remote GPU model servers, API providers/keys, and bidirectional DSH/BS sessions across machines and operating systems.

- **Cross-computer peers & SSH GPU model tunnels**: Added `bscode peers` (`add`, `remove`, `status`, `import`, `sync`) and TUI `/peers`. Remote GPU inference servers on a peer laptop or workstation are imported with automatic loopback SSH tunnels (`--ssh-tunnel <host:port>`, `peers import --local`), primary/fallback SSH host failover, and clean teardown on exit.
- **Bidirectional cross-OS DSH/BS chat sync**: Added `bscode sync` (and TUI `/sync` + automatic post-turn/exit sync when `--auto-sync` is enabled). Remaps project paths and rewrites zstd multi-frame session headers safely across macOS/Linux (`mapPeerPath`, `reanchorSessionCwd`), merges custom session titles, pulls missing sessions on `--resume`, and registers stub compatibility adapters (`resumeCompatConfig`) when continuing a session started on a peer's provider or reasoning profile.
- **Cross-machine API provider & key import**: `bscode peers import --api [--with-key]` imports API provider presets, OpenRouter model entries, and encrypted keys over SSH, with header redaction in `settingsView` and expanded `bs-bridge` path protection for peer sync state and DSH credentials.
- **LAN/peer telemetry & recovery**: Extended local optimizations (`isPrivatePeerUrl`) to LAN/Tailscale/`.local` peers and added streaming SSE `stats` parsing (`ttft_s`, reused/decode tokens, tok/s, speculative accept ratio).
- **Linux & npm 12 installer compatibility**: Updated `install.sh`, `src/install.ts`, and `scripts/release.mjs` for npm 12 `pack --json` / shrinkwrap `npm ci` behavior and Linux non-CoW `cp` reflink fallbacks.

## v1.1.0

Release optimizing local inference speed, SSD prefix caching, live telemetry, and automatic recovery.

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
