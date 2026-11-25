# Changelog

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
