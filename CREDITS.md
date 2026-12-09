# Credits

BS stands on other people's work. Thank you.

## Terminal UI design: Grok Build

- Source: https://github.com/xai-org/grok-build (commit 2bdd1d6)
- License: Apache-2.0, Copyright 2023-2026 SpaceXAI
- What BS inspired: the look and layout of the Grok Build TUI — the night
  color palette ("bsnight"), the welcome card, the prompt box, the top and
  status bars, mode badge colors, and transcript glyphs.
- Implementation: BS does not ship any upstream Grok Build source code;
  `src/tui.c` is a from-scratch C11 ANSI/VT100 implementation.

## Session format & agent harness design: DeepSeek Harness

- Source: https://github.com/deepseek-ai/deepseek-harness
- License: MIT, Copyright (c) 2026 DeepSeek
- What BS uses: compatibility with the DeepSeek Harness v4 multi-frame zstd
  session log format and tool/subagent conventions. BS is not affiliated with or
  endorsed by DeepSeek.

## Libraries

Pure C11 standard library (`libc`, `libm`, `libpthread`, `libdl`) with zero
build-time third-party dependencies; OpenSSL 3 (`libssl` / `libcrypto`) and
`libzstd` are loaded lazily via `dlopen` only when TLS/HTTPS or compressed
sessions are used.

## License texts

See `LICENSE` (BS, MIT), `NOTICE`, and `licenses/third-party/`.
