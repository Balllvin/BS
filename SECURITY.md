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
4. **npm registry (`registry.npmjs.org`)** during `install.sh` or `bscode update`
   when installing dependencies from `npm-shrinkwrap.json`.

Run `/privacy` in the TUI at any time to inspect active endpoints and storage
paths.

## API keys & secret protection

- Saved keys live in `~/.bs/keys.json` with `0600` permissions inside `~/.bs`
  (`0700`). BS never silently reads `.env` files (use `bscode login --import-env`
  to import explicitly).
- API keys are passed to the harness over a private bridge pipe rather than
  process environment variables, so tool subprocesses (`bash`, skills, MCP)
  cannot inspect them via `env`.
- Logs, stderr, and session transcripts redact bearer tokens and known key
  prefixes.
- Sensitive paths (`~/.bs/keys.json`, `~/.bs/logs`, `~/.ssh`, `~/.aws`, browser
  profiles, `.env` files, and similar credential locations) are hidden from the
  shell sandbox and refused by file tools.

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
- Every TUI transition into `always-approve` prompts for confirmation with No
  preselected. Headless runs refuse a saved `always-approve` setting unless
  explicitly passed via `--yolo` / `--always-approve` / `--dangerously-skip-permissions`.

## Reproducible installs & updates

- `install.sh` and `bscode update` verify `SHA256SUMS` before unpacking, stage
  into a temporary directory, and run `npm ci --omit=dev --ignore-scripts`
  against the shipped `npm-shrinkwrap.json` so exact versions and integrity
  hashes are enforced and no dependency lifecycle scripts run.
- Every staged file is verified against the release manifest and smoke-tested
  before replacing the active installation.
- Audit any installed copy anytime with `bscode update --verify`.

## Known limitations

- `always-approve`, `--sandbox off`, `sandbox_mode off`, and `!cmd` in the TUI
  are unsandboxed by design.
- `auto` mode auto-approves destructive commands within the workspace sandbox.
- On Linux Landlock, sensitive files created after a command starts inside an
  already-granted folder are not retroactively hidden (bubblewrap does not have
  this limitation).
- Running with `BS_NO_BRIDGE=1` disables bridge-enforced network blocking and
  path hiding (env scrubbing and file-tool checks remain active).
- MCP servers run outside the shell sandbox with a scrubbed environment; only
  configure trusted servers.
- The bridge plugin hooks internals of `@deepseek-ai/dsh` `0.2.2-rc.5`; run
  `bscode doctor` after any backend change to verify bridge health.
