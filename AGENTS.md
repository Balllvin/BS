# AGENTS.md

BS Code (`bscode`) is a pure C11 terminal coding agent with PTC (`run_code`), isolated background virtual screens (`screen`), background jobs (`bg_job` / `timer` / `Ctrl+B`), and cross-computer peer mesh (`peerd`).

## Architecture

- `src/core/` — Buffers, arenas, JSON AST, crypto/UTF-8/path utils, zstd wrapper, config & model catalog
- `src/net/` — Lazy OpenSSL TLS, HTTP/1.1 + SSE client, LLM request/stream parsers, `peerd` daemon, peer sync/tunnels, self-update
- `src/agent/` — Agent session lifecycle, turn loop, context compaction, DSH v4 zstd session storage
- `src/tools/` — Core FS/shell tools, PTC Python JSON-RPC bridge, guard/sandbox, MCP stdio/HTTP client, background jobs & timers, isolated virtual screens & user tile manager
- `src/tui/` — VT100 TUI state, streaming markdown renderer, transcript layout, clipboard paste, input, modals, slash commands
- `src/cli/` — CLI entrypoint & subcommands
- `scripts/` — Structure/brand/release gates (`check_structure.py`, `brand-check.mjs`, `release.mjs`)
- `tests/` — C11 unit tests (`test_bscode.c`, `test_*.c`) and Python E2E suite (`e2e.py`)

## Non-Negotiable Rules

1. **Pure C11 only (`-std=c11 -Wall -Wextra -Wshadow`).** Zero Swift, zero Rust, zero Node runtime dependencies in `bscode`.
2. **File size gate (`<= 500` lines):** Every `.c` and `.h` file under `src/` must stay at most 500 lines (`make check-structure`). Split by domain before growing a file past 500 lines.
3. **One owner per job:** Reuse `Buf`, `Arena`, `Json`, and shared helpers across `src/` rather than duplicating parsers or HTTP/process wrappers.
4. **Background screen isolation:** Automated GUI/terminal interaction uses `screen` (headless `sway` on Linux, `cua-driver` background PIDs on macOS) and auto-closes on idle/max-lifetime. `user_tiles` is strictly separate and requires explicit user intent + approval.
5. **Verification:** Run `make check-structure && make clean && make && make test && python3 tests/e2e.py` before committing or releasing.
