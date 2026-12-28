# Security

## Reporting a vulnerability

Please report security issues privately through GitHub Security Advisories on
`Balllvin/BS` rather than in a public issue.

## Network & telemetry

BS has zero telemetry, zero OpenTelemetry collectors, zero feedback uploads,
and no remote kill switches. Outbound connections occur only to:

1. **Your configured model provider** (`openrouter.ai`, a local server, or a
   provider you added).
2. **OpenRouter web tools** (`web_search` / `web_fetch`) when enabled and
   authorized (blocked in `strict` sandbox).
3. **Configured peers (`bscode peerd`)** over pinned-TLS (SHA-256 certificate
   fingerprint verification + constant-time Bearer token auth) or SSH when you
   run peer sync/tunneling.
4. **GitHub (`api.github.com` / `github.com`)** when checking for or downloading
   `bscode` releases (`bscode update`, or the optional daily notice). Disable
   the daily check with `auto_update = false` (`updateCheck: false`) or
   `BSCODE_NO_UPDATE_CHECK=1`.

Run `/privacy` in the TUI at any time to inspect active endpoints and storage
paths.

## API keys & storage isolation

- Saved keys live in `~/.bs/keys.json` (`0600`) inside `~/.bs` (`0700`). BS
  reads keys only from environment variables and `~/.bs/keys.json` and does not
  read `~/.dsh/.credentials.yaml` or project `.env` files (use
  `bscode login --import-env` to import explicitly).
- Sessions live in `~/.bs/sessions` (`0700`, files `0600`), completely isolated
  from third-party agent directories.
- Tool subprocess environments scrub variables containing `KEY`, `TOKEN`, or
  `SECRET`.
- Sensitive paths (`~/.bs/keys.json`, `~/.bs/config.json`, `~/.bs/sessions`,
  `~/.bs/logs`, `~/.bs/peer-tokens.json`, `~/.bs/peerd-key.pem`, `~/.ssh`,
  `~/.aws`, browser profiles, `.env` files, and legacy `.dsh` paths) are hidden
  from the shell sandbox and refused by file tools.

## Sandbox & destructive command guard

- `ask` (default) and `workspace-write` confine writes to the project and temp
  directories (`bwrap` on Linux, `sandbox-exec` on macOS) and block shell
  network access unless explicitly approved or started with `--tool-network`.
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

- `install.sh` and `bscode update` download the standalone native C11 release
  archive, verify its SHA-256 against `SHA256SUMS` before unpacking, smoke-test
  the binary, and replace `~/.local/bin/bscode` atomically.
- Audit any installed binary anytime with `bscode update --verify`.

## Known limitations

- `always-approve`, `--sandbox off`, `sandbox_mode off`, and `!cmd` in the TUI
  are unsandboxed by design.
- `auto` mode auto-approves destructive commands within the workspace sandbox.
- MCP servers run outside the shell sandbox with a scrubbed environment; only
  configure trusted servers.
