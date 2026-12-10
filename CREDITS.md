# Credits

BS stands on other people's work. Thank you.

## Terminal UI design: Grok Build

- Source: https://github.com/xai-org/grok-build (commit 2bdd1d6)
- License: Apache-2.0, Copyright 2023-2026 SpaceXAI
- What BS inspired: the look and layout of the Grok Build TUI — the night
  color palette ("bsnight"), the welcome card, the prompt box, the top and
  status bars, mode badge colors, and transcript glyphs.
- Implementation: BS does not ship any upstream Rust source code; `src/tui/` is
  a TypeScript/Ink implementation built from scratch.

## Agent backend: DeepSeek Harness

- Source: https://github.com/deepseek-ai/deepseek-harness
- Package: `@deepseek-ai/dsh` (used as an unmodified npm dependency)
- License: MIT, Copyright (c) 2026 DeepSeek
- What BS uses: the agent loop, tools (shell, read, edit, write, grep, glob,
  web search and fetch, todos, subagents, skills), the sandbox and approval
  policy, session storage, and the Agent Client Protocol (ACP) server. BS is
  built on DeepSeek Harness and is not affiliated with or endorsed by DeepSeek.

## Libraries

Ink and React (MIT), the Agent Client Protocol TypeScript SDK (Apache-2.0),
js-yaml (MIT), string-width (MIT), TypeScript (Apache-2.0).

## License texts

See `LICENSE` (BS, MIT), `NOTICE`, and `licenses/third-party/`.
