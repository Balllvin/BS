# Security

## Reporting a vulnerability

Please report security issues privately through GitHub Security Advisories on
`Balllvin/BS` rather than in a public issue.

## Network & telemetry

BS has zero telemetry. Harness telemetry, feedback upload, vendor login, and
remote listeners are disabled. Outbound connections occur only to:

1. **Your configured model provider** (`openrouter.ai` or a provider you added).
2. **OpenRouter web tools** (`openrouter:web_search` / `openrouter:web_fetch`)
   when enabled and using an OpenRouter key (blocked in `strict` sandbox).
3. **GitHub (`api.github.com` / `github.com`)** when checking for or downloading
   `bscode` releases (`bscode update`, or the optional daily notice). Disable the
   daily check with `auto_update = false` or `BSCODE_NO_UPDATE_CHECK=1`.
4. **User-configured peers (`bscode peers` / `peerd`)** when explicitly paired or
   invoked: `peerd` serves HTTPS (TLS) with SHA-256 certificate pinning,
   constant-time bearer authentication, and a strict allowlist of local
   loopback model server ports (falling back to user-configured SSH targets).

Run `/privacy` in the TUI at any time to inspect active endpoints and storage
paths.

## API keys & secret protection

- Saved keys live in `~/.bs/keys.json` with `0600` permissions inside `~/.bs`
  (`0700`). BS never silently reads `.env` files (use `bscode login --import-env`
  to import explicitly).
- API keys are read in-process from `~/.bs/keys.json` and stripped from child
  tool, shell, Python `run_code` (PTC), and MCP server environments via
  `build_sanitized_env()`, so tool subprocesses cannot inspect them via `env`.
- Provider custom headers are masked (`••••`) in `bscode config show` and peer
  config exports; API keys live in `~/.bs/keys.json` (`0600`) and are excluded
  from config output and child environments.
- Sensitive paths (`~/.bs/keys.json`, `~/.bs/config.json`, `~/.bs/logs`,
  `~/.bs/peerd-key.pem`, `~/.bs/peer-tokens.json`, `~/.bs/peer-sync-state.json`,
  `~/.ssh`, `~/.aws`, browser profiles, `.env` files, and similar credential
  locations) are hidden from the shell sandbox and refused by file tools.

## Sandbox & destructive command guard

- `ask` (default) and `workspace-write` confine writes to the project and temp
  directories and block shell network access unless explicitly approved or
  started with `--tool-network`.
- In `ask` mode, destructive shell commands (`rm`, `rmdir`, `shred`, `mkfs`,
  `dd of=`, `truncate`, `find -delete`, recursive `chmod`/`chown`,
  `git reset --hard`, `git clean -f`, force pushes, `git checkout -- .`,
  `git restore`, `git branch -D`, and similar) always prompt even if a tool
  rule was previously allowed.
- The command guard parses compound lines recursively (`bash -c`/`sh -c`/`zsh -c`,
  `eval`, `env`, `xargs`, `sudo`/`doas`, `nohup`, `timeout`, `nice`,
  `command`/`exec`/`builtin`, `find -exec`, `$(...)`, backticks, subshells,
  pipelines, and shell heredocs). Unparseable lines prompt for approval.
- `/always-approve` prompts for confirmation with No preselected; `Shift+Tab`
  cycles directly through `ask → plan → auto → always-approve`. Headless runs
  refuse a saved `always-approve` setting unless explicitly passed via `--yolo` /
  `--always-approve` / `--dangerously-skip-permissions`.

## Reproducible installs & updates

- `install.sh` and `bscode update` download the platform native binary, verify
  `SHA256SUMS` before staging, smoke-test the binary, and atomically replace
  the active installation.
- Audit any installed copy anytime with `bscode update --verify`.

## Known limitations

- `always-approve`, `--sandbox off`, `sandbox_mode off`, and `!cmd` in the TUI
  are unsandboxed by design.
- `auto` mode auto-approves destructive commands within the workspace sandbox.
- MCP servers run outside the shell sandbox with a scrubbed environment; only
  configure trusted servers.
