# Changelog

## v3.0.2

- Fix public updater repository defaults; release packaging selects the same repository for the binary and installer and verifies the packaged update channel before publishing. Private releases retain an explicit repository override.

## v3.0.1

Mouse highlighting and remote clipboard copy fixes:

- **Fixed mouse drag-highlight selection (`src/tui/tui_input.c`, `tui_main.c`, `tui_commands.c`)**: Processed release coordinates on `K_M_UP` so fast drags without intermediate motion events still highlight and copy; reset stale `drag_moved` and `csel_active` flags on mouse-down; enabled/disabled DEC mode `1000` alongside `1002` and `1006` for broader terminal compatibility.
- **Fixed remote SSH and macOS `Terminal.app` clipboard copy (`src/tui/tui_session.c`, `tui_harness.c`, `cli.c`)**: Wrapped interactive SSH sessions in a POSIX PTY (`bs_remote_ssh_pty`) with a streaming OSC-52 filter (`bs_osc52_filter_feed`) that decodes OSC-52 clipboard writes from the remote host directly into the local clipboard (`pbcopy` / `wl-copy` / `xclip` / `xsel`) and strips handled sequences so `Terminal.app` never drops or beeps on them. Updated `tui_copy_to_clipboard` to use ST-terminated OSC-52 (with tmux DCS passthrough when local inside tmux) and raised the OSC-52 limit to 128 KiB.

## v3.0.0

Modular harnesses, per-harness LoRA adapters, reasoning placement modes, and a full security/reliability hardening pass:

- **Modular harness architecture & drop-in plugins**: Built-in `pi`, `oppi`, `omp`, and `codex` harness adapters plus drop-in `bs-jsonl` plugin harnesses discovered from disk, with `bscode harness init`, `bscode harness test`, and a porting guide in `HARNESSES.md`.
- **Base model + per-harness LoRA adapters**: Added first-class adapter routing (`/lora`, `bscode harness lora`, `--lora`, `harnessLoras` in user/project config) with slashless local adapter suffix preservation and `base:adapter` / `base+adapter` model resolution.
- **5 reasoning placement modes**: Added `/reasoning` and `ui.reasoning` to control where reasoning blocks render across harnesses and sessions.
- **Core, network & `peerd` hardening**: Fixed URL/header CRLF injection and redirect downgrade checks, strict duplicate-free `Content-Length` handling, non-blocking `bs_tls_write(..., timeout_ms=0)`, IPv6 loopback parsing in `peerd`, bounded zstd decompression (`64 MiB`) and download caps (`128 MiB`), `getentropy`/`arc4random_buf` RNG without weak fallback, path-traversal validation in `peers sync` (peerd and SSH), XML/systemd escaping for daemon install, `FD_CLOEXEC` + process-group timeouts, atomic `session-titles.json` writes, and secret masking for MCP `env`/`headers` in serialized config.
- **Sandbox, tool & CLI hardening**: Extended `bs_sandbox_wrap_argv` (`bwrap`/`sandbox-exec`) to `bg_spawn_cmd` and `run_code` PTC workers with fail-closed behavior and `mkstemp` background logs; expanded sensitive env stripping (`PASSWORD`, `PASSWD`, `CREDENTIAL`, `AUTH`, `COOKIE`, `DATABASE_URL`, `REDIS_URL`, preserving `XAUTHORITY`); tightened shell guard (`$(( ))` nested substitutions, `git push :branch`, `perl -E`, attached `su -c`), `APPROVE_ALWAYS` Bash rules, symlink-aware deny rules, and SSRF protection in `web_fetch`; preserved file modes and rejected FIFOs/embedded-NUL files in `tools_fs`; added CLI validation, `termios` no-echo API key prompts, stdin cap, mutex-guarded streaming JSON/trace writes, and clean `ProviderConfig` teardown.
- **Release, install & warning cleanup**: Packaged `HARNESSES.md` in `scripts/release.mjs` and `install.sh` (docs installed to `~/.local/share/bscode`), added `darwin-arm64` ad-hoc codesigning, strict `SHA256SUMS` suffix matching, symlink rejection, atomic `mv -f` installs, `COPYFILE_DISABLE`/no-xattrs tarballs, pre-release checks (`--skip-checks` to bypass), binary-safe `scripts/brand-check.mjs` using `fileURLToPath`, and resolved GCC `-Werror` warnings (`-Wstringop-overflow`, `-Wformat-truncation`, `-Wmisleading-indentation`).

## v2.5.0

Standalone `~/.bs` storage and full decoupling from `~/.dsh`:

- **Dedicated `~/.bs/sessions` session store**: `sessions_root()` now defaults to `<BS_HOME>/sessions` (`~/.bs/sessions`, still overridable via `BS_SESSION_STORE`) instead of `~/.dsh/sessions`, and `bscode peers sync` SSH fallbacks sync `~/.bs/sessions`.
- **Self-contained credentials & zero `~/.dsh` reads**: Removed the legacy `~/.dsh/.credentials.yaml` fallback from `get_api_key()` and stopped auto-creating `~/.bs/harness`; BS reads keys solely from environment variables and `~/.bs/keys.json` (`0600`).
- **Sandbox & `/privacy` path updates**: Added `~/.bs/sessions` and legacy `~/.bs/harness` to `BS_HOME_HIDDEN`, updated `/privacy` to display `~/.bs/sessions`, and refreshed `SECURITY.md` for the standalone pure-C11 binary.
- **Headless & compaction hardening (included from main)**: `--output-format stream-json` alias and validation, `dory_routed_loops` telemetry stats, compaction liveness governor (C1-C5) + lean DOV+PS subagents, and headless `effort=auto`, JSON error detail, `--no-mcp`, signals & `--timeout`.

## v2.4.2

- **Removed implicit `max_steps` cap when `maxSteps` is `0` or unset**: `src/agent/agent_turn.c` previously substituted `200` (plus 3x `+40` auto-extensions = `320` hard cap) when `s->cfg.max_steps == 0`. `max_steps = 0` now runs without an artificial step limit while keeping cancellation (`bs_agent_is_cancelled`), context-window token compaction (`compact_threshold`), repeated identical tool-call loop nudging (`max_repeat_tool_calls`), `empty_retries`, provider error recovery, `auto_continue`, and 64-step todo reminders intact. Explicit positive `max_steps` values remain enforced with their existing 3x `+40` auto-extensions.
- **Config parity & docs**: `setting_apply` (`src/core/config_core.c`) now accepts `off`, `none`, and `unlimited` for `max_steps` (setting `0`), matching `max_agents` and `max_total_agents`. Updated `COMMANDS.md` and added `test_max_steps_unlimited` in `tests/test_bscode.c`.

## v2.4.1

- **Eliminated bottom-half screen flashing in TUI (`Terminal.app` & SSH)**: replaced unconditional `\x1b[2J` full-screen clears in `tui_render_ui` with a 12-byte-per-cell virtual grid compositor and differ (`tui_flush_frame` in `src/tui/tui_main.c`, `src/tui/tui_render.c`, `src/bs_agent.h`). Composites modals over transcript rows in memory (preventing peek-through flicker), coalesces SGR escapes, erases blank row tails with `\x1b[K` after resetting SGR (no BCE background bleed), emits 0 bytes on unchanged redraws, refreshes cleanly in place on `SIGWINCH`, and reduces a 100 ms spinner tick on a 120×36 chat from 5,910 B to 57 B (`5,910 B -> 0 B` idle, `7,630 B -> 1,503 B` modal open, `5,910 B -> 819 B` modal close, `5,910 B -> 284 B` toast clear).
- **Tests**: added `test_tui_diff_no_flicker` in `tests/test_bscode.c` covering zero `\x1b[2J`, idle 0-byte frames, minimal spinner diffs, modal occlusion/restoration, `\x1b[K` trailing-erase, and resize redraws.

## v2.4.0

- **DeepSeek Harness (`dsh-v0.3.0-rc.4`) PTC runtime updates**: persistent scoped-REPL state across `run_code` calls (`PyCF_ALLOW_TOP_LEVEL_AWAIT`, trailing-expression capture, legacy top-level `return` with `global` persistence, protected host bindings), `inspect(...)` helper, exact-once `<system-reminder>` on PTC state reset (crash, timeout, cancel, `max_calls` abort, or `cwd` change), evaluation-scoped `run_id` abort/stale-call guard preventing dangling background tasks from calling host tools after completion, timeout-scaled `max_calls` (`1024/min`, min `256`, default `2048` at 2m) with hard program abort even if caught in `try/except`, bounded 64 KiB `stdout`/`stderr` capture with `[output truncated]` preserving completion values, 4 KiB wire-budgeted idle async errors, optional `description` parameter compatibility on `run_code`, and unified `ptc_run_for_ctx`.
- **Local Sun priority headers**: injected `X-Sun-Priority` and `X-Sun-Pin-Tier` headers for local Sun requests (`66420da`).

- Added `ptc-only` `harness_mode` (DeepSeek-harness single-tool mode) exposing only `run_code` in the `tools` JSON array (`[]` when `run_code` is disallowed) while appending async Python `tools.<name>(...)` declarations derived from tool schemas to the system prompt (`src/core/config_core.c`, `src/tools/tools_exec.c`, `src/agent/agent_turn.c`).
- Rendered SoloSpec `spec_accepted` / `spec_proposed` telemetry as `spec <pct>% (<accepted>/<proposed>)` in the TUI status bar when `spec_proposed > 0`, and expanded the status bar metric array from 6 to 7 slots (`src/tui/tui_render.c`).
- Documented `BS-1.0-Nano` (`3B-Based-Looper` / `3B-Based-Looper-QAD`), SoloSpec telemetry, and `ptc` vs `ptc-only` vs `standard` modes in `skills/bs-local/SKILL.md` and `README.md`.
- Added unit and end-to-end tests in `tests/test_bscode.c` covering `ptc-only` config validation, single-tool schema output, Python SDK declarations, allowlist filtering, HTTP payload capture, and status bar spec telemetry rendering.

## v2.3.5

- **Prefill-inclusive `tok/s` & whole-session averaged `TTFT` / `tok/s` / `cache %`**: `tok/s` now measures true effective output throughput (`output_tokens / (total_time - tool_call_time)` = `output_tokens / sum(LLM request time)`), including prefill and decode while excluding tool execution time. `tok/s`, `TTFT`, and `cache %` are now maintained as lightweight O(1) whole-session running averages across the status bar, prompt border, subagents, resumed sessions, JSON output (`avg_ttft_ms`), and `bscode usage` (`cache_hit_pct`).
- **Accurate cache hit rate & Splash TTFT**: fixed Anthropic prompt token accounting (`input_tokens + cache_read_input_tokens + cache_creation_input_tokens`), added DeepSeek `prompt_cache_hit_tokens`, and used full `metrics.request_latency.ttft_ms` / wall-clock TTFT on Splash instead of GPU-prefill-only `prompt_ms`.

## v2.3.4

- **Scoped `max_total_agents` to local/Mac models only (default `20`)**: `bs_route_uses_local_slot()` now gates global agent slots strictly on loopback and private peer (`mac`) routes so OpenRouter and other cloud models never consume or wait on local Mac slots. Raised the default `maxTotalAgents` cap from `10` to `20`.

## v2.3.3

Subagent wake-up reliability, instant `Ctrl+B` on wait tools, PTC recursion guard, and done-subagent inspection fixes (from live session transcript audit):

- **Immediate subagent completion wake-up in `timer` & `bg_job`**: `timer` and `bg_job(action="wait")` now wake within `<= 25ms` (`reason: "subagent_done"`) the moment any background subagent finishes, and `timer(until_job_id=...)` now accepts subagent call IDs (`call_...` / `#N`) instead of returning `unknown until_job_id`.
- **Instant `Ctrl+B` on `timer`, `bg_job wait`, and `bash`**: Wired `bg_flag` into `timer` and `bg_job(action="wait")` and tightened poll step to `25ms` across `timer`, `bg_job`, `sandbox`, and `subagent` waits so `Ctrl+B` returns immediately (`reason: "backgrounded"`).
- **Prevented nested `run_code` PTC deadlock & clearer agent context**: `ptc_bridge_cb` now immediately rejects recursive `tools.run_code(...)` calls (eliminating 122s `PTC timed out` stalls), `subagent` explains that background subagents deliver automatically if called with `action="wait"`, and the system prompt includes the current execution host (`Host: <hostname>`).
- **Open done subagent sessions reliably via click or `Enter` (live & resumed)**: Clicking a subagent card header opens the full-screen viewer immediately on mouse-down, chat click drag-threshold tolerates 1-cell jitter without dropping clicks, routine worker events no longer drop in-flight mouse clicks, chat keyboard navigation (`↑`/`↓`) auto-scrolls the selected card into view so `Enter` always opens it, and resumed sessions now hydrate background subagent completion summaries into their subagent cards.

## v2.3.2

Fixes for remote-host labeling, `/remote` dropdown execution, list scroll clamping, and clean SSH exit:

- **Client-aware `/remote` host labeling & config sync**: Forwards `BS_CLIENT_HOST` when launching over SSH so `/remote` labels the computer you are sitting at (e.g. `pc1`) as `local (this computer)` and the remote execution host (`serv1`) as `active · remote (running here)`. Removed the redundant standalone `local` / `local (off)` option and automatically syncs `/remote <host>` changes back to the client machine's `~/.bs/config.json`.
- **Fixed `/remote ` dropdown selection**: Wired `set_drop_scope_flags()` for `/remote` so selecting a host from the `/remote ` dropdown with `Enter`, `Tab`, or mouse click executes `/remote <host>` instead of reporting `! unknown command`.
- **Fixed dropdown & picker scroll blank trailing row**: `list_vis_start()` now keeps `vis_start = 0` whenever all items fit inside the visible box (`total <= maxs`), preventing scrolling to the bottom item from leaving an empty trailing row.
- **Quiet SSH exit & session resume hint**: Added `-q` to remote SSH invocations to suppress OpenSSH's `Shared connection to ... closed.` message on exit, and print `Resume: bscode -r <session_id>` on interactive TUI exit when a session was recorded.

## v2.3.1

Transparent remote-host execution, auto-loaded `AGENTS.md`, dashboard new-chat prompt box, proper first-message chat naming, in-process concurrent chats, and per-chat vs global agent limits:

- **Transparent remote-host execution & `/remote` picker**: Added `remoteHost` (`--remote <host>`, `--local`, `BS_REMOTE_HOST`, and interactive `/remote` picker + autocomplete dropdown listing local host, configured peers, and custom SSH host) with self-host detection (zero self-SSH loops), `peer->ssh` resolution, smart `cwd` mapping, and `BS_REMOTE_ACTIVE=1` recursion protection. Untrusted project configs are blocked from setting `remoteHost`.
- **Auto-loaded `AGENTS.md`**: Automatically loads global `~/.agents/AGENTS.md` and project `<cwd>/AGENTS.md` (deduplicated by `realpath`, up to 64 KiB each) into the static system prompt prefix.
- **Sessions / Dashboard bottom prompt textbox**: `/dashboard` (`F3`) keeps the live multi-line prompt textbox active at the bottom — start typing and press `Enter` to immediately create and send a brand-new chat while parking any running chat in the background; use `↑`/`↓` or click to switch sessions and `Ctrl+F` to filter.
- **Proper chat naming by user's first message**: Skips internal system/subagent/recovery user messages, collapses whitespace/newlines cleanly, displays up to 80 chars of the user's first message in both saved sessions and active/background dashboard entries (respecting explicit `/rename` overrides).
- **Multiple concurrent chats & two-tier agent limits (5 per chat, 10 global)**: Removed busy locks on `/new`, `/resume`, and `/dashboard` via per-chat `TuiChatEvq` + `TuiBgChat` background parking, live event draining, and instant switching. Default per-chat limit is `max_agents = 5` and global cross-process/in-process `flock()` slot cap is `max_total_agents = 10` (deadlock-free across nested subagent depths), both configurable via `/max-agents`, `/max-total-agents`, and `/settings`.

## v2.3.0

Vantablack theme is now the default look of `bscode`, ported from the omarchy `vantablack` theme (`/usr/share/omarchy/themes/vantablack/colors.toml`) and applied across the whole TUI palette:

- **Vantablack default theme**: Pure-black surfaces (`#000`/`#090909`/`#1a1a1a`), crisp white foreground (`#ffffff`/`#ececec`), and monochrome gray accents derived from the omarchy theme (`accent #8d8d8d`, `muted #7a7a7a`, theme red/yellow/green/cyan/magenta/orange/brown grays) â every status, diff, modal, panel, and markdown color now renders in the same palette as the omarchy vantablack desktop.
- **Zero-cost change**: Palette is a single compile-time `Rgb[23]` table; no runtime branches, no perf or feature changes.

## v2.2.5

Upstream DeepSeek Harness (`dsh-v0.2.3-alpha.3` / `alpha.4`) reliability ports and a full lightweight refactor (`-512` net lines across `src/`, 997 passing tests):

- **Pre-execution tool-argument validation & smarter HTTP/SSE retries**: Validates completed tool-call arguments as JSON objects before committing history or running sibling tools (`LLM_INVALID_TOOL_ARGS` clean retry), honors `Retry-After` / `Retry-After-Ms` headers, classifies HTTP errors by status code first (preventing `5xx` bodies mentioning `401` from aborting as auth failure), retries Gemini `MALFORMED_RESPONSE` and upstream SSE failures cleanly, omits `reasoning_effort: "none"` on always-reasoning models, and wires Anthropic thinking effort budgets safely below `max_tokens`.
- **Resilient tools, MCP, PTC & linked Git worktree sandbox**: Tracks dynamic `Mcp-Session-Id` headers on Streamable HTTP MCP servers with automatic re-initialization and single retry on expired sessions (`404`/session `400`), captures unhandled PTC background async task exceptions (`[background async error]`) and retires PTC workers on `cwd` change, avoids false-positive repeat-tool loop trips on wait/poll tools (`timer`, `bg_job` status/output/wait, `screen` screenshot), adds stale `todo_write` reminders and interrupted-turn detection on `--resume`, adds structured user-stopped subagent diagnostics, and grants validated writable access to linked Git worktree metadata in `workspace-write` mode on Linux and macOS.
- **More lightweight & faster runtime**: Heap-allocates and immediately frees finished subagent `AgentSession` + prompt (>95% less retained subagent memory), moves subagent init out of `SubPool.mu` with lock-free O(1) atomic polling, introduces zero-copy `bs_agent_history_push_take` and `arena_reset`, removes per-line/per-frame TUI heap churn (`tui_b_clip_oneline`, hoisted buffers, `buf_take` spans, single-`memset` hitbox reset), removes dead wrappers and consolidates shared helpers, and fixes `/new` and `/rewind` to clear `history_bytes`, `sanitized_up_to`, `resumed_interrupted`, and `steps_since_todo`.

## v2.2.4

Asynchronous background subagents with immediate per-subagent completion delivery, per-subagent live `tok/s`, and full per-message performance logging:

- **Background subagents never cancelled on `[Send]` / `Ctrl+B`**: Moved subagents onto a session-owned `SubPool` with independent per-subagent cancel flags, parent-thread child session snapshotting, thread-safe approval/MCP serialization, and automatic thread-stack reaping. Sending a queued follow-up message backgrounds running subagents instead of aborting them with `INTERRUPTED`, while explicit `Ctrl+C` still cancels cleanly.
- **Immediate per-subagent completion delivery (no more blocking on the slowest subagent)**: Each finishing subagent immediately flips its card from `running` to `✓ done` / `✗ error` and wakes the main agent with its result while sibling subagents continue running in background—eliminating multi-minute stalls waiting for the slowest worker.
- **Per-subagent live `tok/s` on cards & full-screen viewer**: Relays live `subagent_stats` independently of parent stats and renders `· N tok/s` between `· N tools` and `[Open full screen ->]` with width-aware narrow-terminal budgeting, plus live `· N sub` count in the prompt box title.
- **Per-message performance logging (`TTFT`, `tok/s`, `totalMs`, `cachedTokens`, tool `durationMs`)**: Captures accurate `ttftMs`, authoritative `tokPerSec`, `totalMs`, `cachedTokens`, and `cacheHitPct` on every `assistant/message` (including pure tool-call turns) and `durationMs` on every `tool/result`, surfaced in `bscode sessions usage` and `bscode sessions export`.

## v2.2.3

Crash-proof queued `[Send]` with automatic backgrounding, cleaner zero-wrap TUI with highlight-to-copy, shared C11 helpers, and self-healing agent/transport recovery:

- **Crash-proof queued `[Send]` & automatic command backgrounding**: Fixed use-after-free/double-free on queued prompt send via unified `tui_queue_take`, synced `send_on_idle`/`editing_queue_idx`, and backgrounded any running foreground shell command when `[Send]` interrupts a turn so work continues in the background while the queued follow-up runs immediately.
- **Simplified, zero-wrap TUI & resize stability**: Moved live busy spinner, elapsed time, `tok/s`, and background-job count into the prompt box top border (eliminating the 1-row chat height jump on turn start/end), added atomic right-side metric drop in the status bar and single-line footer hints that never wrap onto two lines, compacted queue controls to `[Send] [Edit] [×]`, and added async-signal-safe terminal restore on exit/crash.
- **Prompt & output text selection with auto-copy**: Added SGR `?1002` mouse drag tracking and `Shift+Arrows/Home/End` + `Ctrl+Shift+C` selection in both the prompt input box and agent transcript output (with top/bottom drag scrolling); highlighting text automatically copies via OSC 52 and native clipboard (`wl-copy`/`xclip`/`xsel`/`pbcopy`) with FD isolation and `SIGPIPE` protection, while single-clicking chat blocks still toggles folds and opens subagent modals.
- **Self-healing agent & zero silent failures**: Added short-history (`<= 6` messages) `LLM_CONTEXT_EXCEEDED` head+tail trimming, unsupported media stripping on non-vision models, fallback-error preservation, mid-turn dead-route refresh, unconditional empty/thinking-only recovery nudges with session persistence, final `tools=NULL` summary turn at `max_steps`, aligned MCP client indexing, FNV-1a repeat-call hashing, and explicit error surfacing across `apply_patch`, `read` (EOF), `glob`/`grep`, `run_code` (`ptc_run_c` cancel + exception + stderr), `web_fetch`/`web_search`, `bg_job`, `mcp`, `subagent`, and `peers sync`.
- **Hardened `peerd` & HTTP/SSH peer transport**: Tuned `SO_KEEPALIVE`, fair IPv6/IPv4 connect deadlines, idempotency-safe pooled socket draining, 300 s local-peer SSE timeout, 2000 ms `peerd` health probes, SSH keepalives with `ControlMaster=no` on dedicated tunnels, allowlist refresh-on-miss, TLS `WANT_WRITE` polling, `1xx` interim response handling, and `Connection: close` proxy header rewriting.
- **Shared C11 modules**: Consolidated JSON string/KV helpers, `buf_consume`, monotonic timing (`now_mono_ms`), `bs_write_all_fd`, UTF-8 helpers, and TUI rendering/clipboard primitives across the 42-file (`<= 500` lines/file) codebase with 815 passing tests (release + ASan/UBSan).

## v2.2.2

Interruptible queued prompts: queued messages now carry an inline `[Send]` control that stops the running turn and sends immediately:

- **Queue `[Send]` button interrupts the running turn**: The queued-prompt bar now renders `[Send]` (left of `[Edit]`); clicking it while the agent is busy cancels the in-flight turn and starts a new one with that queued message as soon as the turn stops (keyboard `/queue send` still waits for idle turns).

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
