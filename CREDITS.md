# Credits

BS stands on other people's work. Thank you.

## Terminal UI design: Grok Build

- Source: https://github.com/xai-org/grok-build (commit 2bdd1d6)
- License: Apache-2.0, Copyright 2023-2026 SpaceXAI
- What BS inspired: the look and layout of the Grok Build TUI — the night
  color palette ("bsnight"), the welcome card, the prompt box, the top and
  status bars, mode badge colors, and transcript glyphs.
- Implementation: BS does not ship any upstream Grok Build source code;
  `src-rs/tui/` is a from-scratch Rust `ratatui` implementation.

## Session format & agent harness design: DeepSeek Harness

- Source: https://github.com/deepseek-ai/deepseek-harness
- License: MIT, Copyright (c) 2026 DeepSeek
- What BS uses: compatibility with the DeepSeek Harness v4 multi-frame zstd
  session log format and tool/subagent conventions. BS is not affiliated with or
  endorsed by DeepSeek.

## Libraries

Rust crates including `ratatui` (MIT), `tokio` (MIT), `hyper` (MIT),
`rustls` (Apache-2.0/ISC/MIT), `zstd` (MIT), `serde` / `serde_json` (MIT/Apache-2.0),
`crossterm` (MIT), `rcgen` (MIT/Apache-2.0), `ignore` (Unlicense/MIT), `similar` (Apache-2.0).

## License texts

See `LICENSE` (BS, MIT), `NOTICE`, and `licenses/third-party/`.
