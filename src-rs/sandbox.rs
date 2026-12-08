use crate::config::SandboxPreset;
use std::collections::HashSet;
use std::env;
use std::fs;
use std::os::unix::fs::PermissionsExt;
use std::path::{Component, Path, PathBuf};

/// Paths relative to the user's home that tool subprocesses and file tools never see.
pub const HIDDEN_HOME: &[&str] = &[
    ".ssh",
    ".gnupg",
    ".aws",
    ".config/gh",
    ".netrc",
    ".git-credentials",
    ".docker/config.json",
    ".kube",
    ".config/gcloud",
    ".azure",
    ".npmrc",
    ".pypirc",
    ".password-store",
    ".config/op",
    ".local/share/keyrings",
    ".dsh/.credentials.yaml",
    ".dsh/credentials.yaml",
    ".dsh/sessions",
    ".dsh/storages",
    ".dsh/.env",
    ".dsh/.env.disabled-by-bscode",
    ".mozilla",
    ".config/google-chrome",
    ".config/chromium",
    ".config/BraveSoftware",
    ".config/microsoft-edge",
    ".config/vivaldi",
    ".config/opera",
    "snap/firefox",
    "snap/chromium",
    ".var/app/org.mozilla.firefox",
    ".var/app/com.google.Chrome",
    ".var/app/org.chromium.Chromium",
    ".var/app/com.brave.Browser",
    "Library/Application Support/Google/Chrome",
    "Library/Application Support/Firefox",
    "Library/Application Support/BraveSoftware",
    "Library/Application Support/Microsoft Edge",
    "Library/Application Support/Chromium",
    "Library/Safari",
    "Library/Cookies",
    "Library/Keychains",
];

const BS_HOME_HIDDEN: &[&str] = &[
    "keys.json",
    "config.json",
    "logs",
    "session-titles.json",
    "session-index.json",
    "cache/session-index.json",
    "peer-sync-state.json",
    "peer-tokens.json",
    "peerd-key.pem",
    "sync-backups",
    "cache/v8",
    "kv-cache",
    "kv-cache-splash",
];

const BS_HARNESS_HIDDEN: &[&str] = &[
    ".credentials.yaml",
    "credentials.yaml",
    "sessions",
    "storages",
    "bs.patch.yml",
    ".env",
    ".env.disabled-by-bscode",
];

#[inline]
fn is_dotenv_name(name: &str) -> bool {
    name == ".env" || name.starts_with(".env.")
}

#[inline]
fn inside(p: &Path, dir: &Path) -> bool {
    p == dir || p.starts_with(dir)
}

fn normalize_lexical(p: &Path) -> PathBuf {
    let mut out = PathBuf::new();
    for comp in p.components() {
        match comp {
            Component::Prefix(x) => out.push(x.as_os_str()),
            Component::RootDir => out.push("/"),
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            Component::Normal(s) => out.push(s),
        }
    }
    out
}

fn resolve_abs(p: &Path) -> PathBuf {
    if p.is_absolute() {
        normalize_lexical(p)
    } else if let Ok(cur) = env::current_dir() {
        normalize_lexical(&cur.join(p))
    } else {
        normalize_lexical(p)
    }
}

fn canon(p: &Path) -> PathBuf {
    if let Ok(c) = fs::canonicalize(p) {
        return c;
    }
    let mut cur = p.to_path_buf();
    let mut tail: Vec<std::ffi::OsString> = Vec::new();
    while let Some(name) = cur.file_name() {
        tail.push(name.to_os_string());
        if !cur.pop() {
            break;
        }
        if let Ok(base) = fs::canonicalize(&cur) {
            let mut out = base;
            for part in tail.into_iter().rev() {
                out.push(part);
            }
            return normalize_lexical(&out);
        }
    }
    normalize_lexical(p)
}

/// Every path the agent's tools must not read: credential stores, browser profiles,
/// BS secrets/logs/caches, and `.env*` files in `$HOME` or ancestor directories above `cwd`.
pub fn hidden_paths(
    home: Option<&Path>,
    bs_home: Option<&Path>,
    cwd: Option<&Path>,
) -> Vec<PathBuf> {
    let mut out = Vec::new();
    let mut seen = HashSet::new();
    let mut push_unique = |p: PathBuf| {
        if seen.insert(p.clone()) {
            out.push(p);
        }
    };

    if let Some(h) = home {
        for r in HIDDEN_HOME {
            push_unique(h.join(r));
        }
    }
    if let Some(bh) = bs_home {
        for r in BS_HOME_HIDDEN {
            push_unique(bh.join(r));
        }
        let harness = bh.join("harness");
        for r in BS_HARNESS_HIDDEN {
            push_unique(harness.join(r));
        }
    }

    let project = cwd.map(|c| canon(&resolve_abs(c)));
    let mut dirs: Vec<PathBuf> = Vec::new();
    let mut dir_seen = HashSet::new();
    if let Some(h) = home {
        let abs = resolve_abs(h);
        if dir_seen.insert(abs.clone()) {
            dirs.push(abs);
        }
    }
    if let Some(ref proj) = project {
        let mut cur = proj.parent().map(Path::to_path_buf);
        while let Some(d) = cur {
            if dir_seen.insert(d.clone()) {
                dirs.push(d.clone());
            }
            cur = d.parent().map(Path::to_path_buf);
        }
    }

    for d in dirs {
        if let Some(ref proj) = project {
            if inside(&canon(&d), proj) {
                continue;
            }
        }
        let Ok(entries) = fs::read_dir(&d) else {
            continue;
        };
        for entry in entries.flatten() {
            let file_name = entry.file_name();
            if let Some(name) = file_name.to_str() {
                if is_dotenv_name(name) {
                    push_unique(d.join(name));
                }
            }
        }
    }

    out
}

/// True when `target` is inside any hidden path or is a `.env*` file in `$HOME` or above `cwd`.
pub fn is_protected(
    target: &Path,
    bs_home: Option<&Path>,
    user_home: Option<&Path>,
    cwd: Option<&Path>,
) -> bool {
    let target_abs = if target.is_absolute() {
        normalize_lexical(target)
    } else if let Some(c) = cwd {
        normalize_lexical(&resolve_abs(c).join(target))
    } else {
        resolve_abs(target)
    };
    let t = canon(&target_abs);
    let list = hidden_paths(user_home, bs_home, cwd);
    if list
        .iter()
        .any(|p| inside(&t, &canon(p)) || inside(&target_abs, p))
    {
        return true;
    }

    let is_dotenv = t
        .file_name()
        .and_then(|s| s.to_str())
        .is_some_and(is_dotenv_name);
    if is_dotenv {
        if let Some(d) = t.parent() {
            if let Some(c) = cwd {
                let project = canon(&resolve_abs(c));
                let above = inside(&project, d) && !inside(d, &project);
                let in_user_home =
                    user_home.is_some_and(|uh| d == canon(&resolve_abs(uh)) && !inside(d, &project));
                if above || in_user_home {
                    return true;
                }
            } else if let Some(uh) = user_home {
                if d == canon(&resolve_abs(uh)) {
                    return true;
                }
            }
        }
    }
    false
}

/// True when an environment variable name looks like a key, token, or secret.
#[inline]
pub fn is_sensitive_env_name(name: &str) -> bool {
    let upper = name.to_ascii_uppercase();
    upper.contains("KEY") || upper.contains("TOKEN") || upper.contains("SECRET")
}

/// Filter an iterator of `(name, value)` pairs, removing sensitive variables.
pub fn sanitize_env_vars<I>(vars: I) -> Vec<(String, String)>
where
    I: IntoIterator<Item = (String, String)>,
{
    vars.into_iter()
        .filter(|(k, _)| !is_sensitive_env_name(k))
        .collect()
}

/// Current process environment with all `KEY`, `TOKEN`, and `SECRET` variables stripped.
pub fn sanitized_env() -> Vec<(String, String)> {
    sanitize_env_vars(env::vars())
}

fn find_in_path(bin: &str) -> Option<String> {
    let path_var = env::var_os("PATH")?;
    for dir in env::split_paths(&path_var) {
        let cand = dir.join(bin);
        if let Ok(meta) = fs::metadata(&cand) {
            if meta.is_file() && (meta.permissions().mode() & 0o111 != 0) {
                return Some(cand.to_string_lossy().into_owned());
            }
        }
    }
    None
}

/// Build Linux bubblewrap (`bwrap`) arguments for `ReadOnly` or `WorkspaceWrite`.
pub fn build_bwrap_args(
    cmd: &str,
    cwd: &Path,
    preset: SandboxPreset,
    allow_net: bool,
    hidden: &[PathBuf],
) -> Vec<String> {
    let mut args = vec![
        "--ro-bind".to_string(),
        "/".to_string(),
        "/".to_string(),
        "--dev".to_string(),
        "/dev".to_string(),
        "--proc".to_string(),
        "/proc".to_string(),
        "--tmpfs".to_string(),
        "/tmp".to_string(),
    ];
    if !allow_net {
        args.push("--unshare-net".to_string());
    }
    if preset == SandboxPreset::WorkspaceWrite {
        let cwd_str = canon(cwd).to_string_lossy().into_owned();
        args.push("--bind".to_string());
        args.push(cwd_str.clone());
        args.push(cwd_str);
    }
    for p in hidden {
        let Ok(meta) = fs::metadata(p) else {
            continue;
        };
        let cp = canon(p).to_string_lossy().into_owned();
        if meta.is_dir() {
            args.push("--tmpfs".to_string());
            args.push(cp);
        } else {
            args.push("--ro-bind".to_string());
            args.push("/dev/null".to_string());
            args.push(cp);
        }
    }
    args.push("--".to_string());
    args.push("/bin/sh".to_string());
    args.push("-c".to_string());
    args.push(cmd.to_string());
    args
}

fn sb_quote(p: &Path) -> String {
    let s = p.to_string_lossy();
    serde_json::to_string(s.as_ref()).unwrap_or_else(|_| format!("\"{}\"", s.replace('"', "\\\"")))
}

fn is_seatbelt_literal(p: &Path) -> bool {
    if p.file_name()
        .and_then(|s| s.to_str())
        .is_some_and(is_dotenv_name)
    {
        return true;
    }
    let s = p.to_string_lossy();
    s.ends_with(".json")
        || s.ends_with(".yaml")
        || s.ends_with(".pem")
        || s.ends_with(".netrc")
        || s.ends_with("credentials")
        || fs::metadata(p).is_ok_and(|m| m.is_file())
}

/// Build macOS Seatbelt `.sb` profile text for `ReadOnly` or `WorkspaceWrite`.
pub fn build_seatbelt_profile(
    cwd: &Path,
    preset: SandboxPreset,
    allow_net: bool,
    hidden: &[PathBuf],
) -> String {
    let mut rules = vec![
        "(version 1)".to_string(),
        "(allow default)".to_string(),
        "(deny file-write*)".to_string(),
    ];
    if preset == SandboxPreset::WorkspaceWrite {
        let cwd_q = sb_quote(&canon(cwd));
        rules.push(format!(
            "(allow file-write* (subpath {cwd_q}) (subpath \"/tmp\") (subpath \"/private/tmp\") (subpath \"/var/folders\") (subpath \"/private/var/folders\"))"
        ));
    }
    if !allow_net {
        rules.push("(deny network*)".to_string());
    }
    for p in hidden {
        let cp = canon(p);
        let kind = if is_seatbelt_literal(p) {
            "literal"
        } else {
            "subpath"
        };
        rules.push(format!(
            "(deny file-read* file-write* ({kind} {}))",
            sb_quote(&cp)
        ));
    }
    rules.join(" ")
}

/// Construct the sandboxed program + argv tuple to run `cmd` under `preset`.
pub fn sandbox_command(
    cmd: &str,
    cwd: &Path,
    preset: SandboxPreset,
    allow_net: bool,
    hidden: &[PathBuf],
) -> Result<(String, Vec<String>), String> {
    if preset == SandboxPreset::DangerFullAccess {
        return Ok((
            "/bin/sh".to_string(),
            vec!["-c".to_string(), cmd.to_string()],
        ));
    }

    #[cfg(target_os = "linux")]
    {
        let Some(bwrap) = find_in_path("bwrap") else {
            return Err(
                "bubblewrap (bwrap) not found in PATH; install bubblewrap or use always-approve"
                    .to_string(),
            );
        };
        let args = build_bwrap_args(cmd, cwd, preset, allow_net, hidden);
        return Ok((bwrap, args));
    }

    #[cfg(target_os = "macos")]
    {
        let profile = build_seatbelt_profile(cwd, preset, allow_net, hidden);
        return Ok((
            "/usr/bin/sandbox-exec".to_string(),
            vec![
                "-p".to_string(),
                profile,
                "/bin/sh".to_string(),
                "-c".to_string(),
                cmd.to_string(),
            ],
        ));
    }

    #[cfg(not(any(target_os = "linux", target_os = "macos")))]
    {
        let _ = (cwd, allow_net, hidden);
        Err("sandboxing is only supported on Linux (bwrap) and macOS (sandbox-exec)".to_string())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::time::{SystemTime, UNIX_EPOCH};

    fn make_temp_dir(label: &str) -> PathBuf {
        let nanos = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .unwrap()
            .as_nanos();
        let dir = env::temp_dir().join(format!("bs-sb-{label}-{}-{nanos}", std::process::id()));
        fs::create_dir_all(&dir).unwrap();
        fs::canonicalize(&dir).unwrap_or(dir)
    }

    #[test]
    fn hidden_home_list_complete() {
        assert_eq!(HIDDEN_HOME.len(), 42);
        for req in [
            ".ssh",
            ".gnupg",
            ".aws",
            ".config/gh",
            ".dsh/.credentials.yaml",
            ".mozilla",
            ".config/google-chrome",
            "Library/Keychains",
        ] {
            assert!(HIDDEN_HOME.contains(&req), "missing {req}");
        }
    }

    #[test]
    fn hidden_paths_and_protection() {
        let root = make_temp_dir("hp");
        let fake_home = root.join("home");
        let bs_home = root.join("bshome");
        let work = fake_home.join("work");
        let proj = work.join("proj");
        fs::create_dir_all(&proj).unwrap();
        fs::create_dir_all(fake_home.join(".ssh")).unwrap();
        fs::create_dir_all(bs_home.join("logs")).unwrap();
        fs::write(fake_home.join(".env"), "A=1\n").unwrap();
        fs::write(fake_home.join(".env.local"), "B=2\n").unwrap();
        fs::write(work.join(".env"), "C=3\n").unwrap();
        fs::write(proj.join(".env"), "D=4\n").unwrap();

        let h = hidden_paths(Some(&fake_home), Some(&bs_home), Some(&proj));
        for rel in [
            ".ssh",
            ".gnupg",
            ".aws",
            ".config/gh",
            ".netrc",
            ".mozilla",
            ".config/google-chrome",
            ".env",
            ".env.local",
            "work/.env",
        ] {
            assert!(h.contains(&fake_home.join(rel)), "missing home hidden {rel}");
        }
        for rel in [
            "keys.json",
            "config.json",
            "logs",
            "session-titles.json",
            "session-index.json",
            "peer-sync-state.json",
            "peer-tokens.json",
            "peerd-key.pem",
            "sync-backups",
            "kv-cache",
            "kv-cache-splash",
            "harness/sessions",
            "harness/.credentials.yaml",
        ] {
            assert!(h.contains(&bs_home.join(rel)), "missing bs_home hidden {rel}");
        }
        assert!(
            !h.contains(&proj.join(".env")),
            "project .env must stay visible"
        );

        assert!(is_protected(
            &fake_home.join(".ssh/id_ed25519"),
            Some(&bs_home),
            Some(&fake_home),
            Some(&proj)
        ));
        assert!(is_protected(
            &bs_home.join("peerd-key.pem"),
            Some(&bs_home),
            Some(&fake_home),
            Some(&proj)
        ));
        assert!(is_protected(
            &work.join(".env.new"),
            Some(&bs_home),
            Some(&fake_home),
            Some(&proj)
        ));
        assert!(!is_protected(
            &proj.join(".env"),
            Some(&bs_home),
            Some(&fake_home),
            Some(&proj)
        ));
        assert!(!is_protected(
            &proj.join("src/main.rs"),
            Some(&bs_home),
            Some(&fake_home),
            Some(&proj)
        ));

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn sanitized_env_strips_secrets() {
        let input = vec![
            ("PATH".to_string(), "/usr/bin".to_string()),
            ("HOME".to_string(), "/home/u".to_string()),
            ("OPENROUTER_API_KEY".to_string(), "sk-or-123".to_string()),
            ("BS_OPENROUTER_API_KEY".to_string(), "sk-or-456".to_string()),
            ("AWS_SECRET_ACCESS_KEY".to_string(), "aws-sec".to_string()),
            ("GITHUB_TOKEN".to_string(), "ghp_123".to_string()),
            ("custom_secret_val".to_string(), "s".to_string()),
            ("my_token".to_string(), "t".to_string()),
            ("BS_PROVIDER".to_string(), "openrouter".to_string()),
        ];
        let out = sanitize_env_vars(input);
        let keys: Vec<&str> = out.iter().map(|(k, _)| k.as_str()).collect();
        assert_eq!(keys, vec!["PATH", "HOME", "BS_PROVIDER"]);

        // Also ensure sanitized_env() never returns any KEY/TOKEN/SECRET var from the live process env.
        for (k, _) in sanitized_env() {
            assert!(!is_sensitive_env_name(&k), "leaked env var {k}");
        }
    }

    #[test]
    fn sandbox_command_danger_full_access() {
        let cwd = Path::new("/tmp");
        let (prog, args) =
            sandbox_command("echo ok", cwd, SandboxPreset::DangerFullAccess, false, &[]).unwrap();
        assert_eq!(prog, "/bin/sh");
        assert_eq!(args, vec!["-c", "echo ok"]);
    }

    #[test]
    fn bwrap_args_generation() {
        let root = make_temp_dir("bwrap");
        let proj = root.join("proj");
        let ssh_dir = root.join(".ssh");
        let key_file = root.join("keys.json");
        let missing = root.join("does-not-exist");
        fs::create_dir_all(&proj).unwrap();
        fs::create_dir_all(&ssh_dir).unwrap();
        fs::write(&key_file, "{}").unwrap();
        let hidden = vec![ssh_dir.clone(), key_file.clone(), missing];

        let ro_args = build_bwrap_args(
            "ls -la",
            &proj,
            SandboxPreset::ReadOnly,
            false,
            &hidden,
        );
        assert!(ro_args.windows(3).any(|w| w == ["--ro-bind", "/", "/"]));
        assert!(ro_args.windows(2).any(|w| w == ["--dev", "/dev"]));
        assert!(ro_args.windows(2).any(|w| w == ["--proc", "/proc"]));
        assert!(ro_args.windows(2).any(|w| w == ["--tmpfs", "/tmp"]));
        assert!(ro_args.contains(&"--unshare-net".to_string()));
        assert!(!ro_args.contains(&"--bind".to_string()));
        assert!(ro_args
            .windows(2)
            .any(|w| w == ["--tmpfs", ssh_dir.to_string_lossy().as_ref()]));
        assert!(ro_args
            .windows(3)
            .any(|w| w == ["--ro-bind", "/dev/null", key_file.to_string_lossy().as_ref()]));
        assert_eq!(&ro_args[ro_args.len() - 4..], ["--", "/bin/sh", "-c", "ls -la"]);

        let rw_args = build_bwrap_args(
            "touch x",
            &proj,
            SandboxPreset::WorkspaceWrite,
            true,
            &hidden,
        );
        assert!(!rw_args.contains(&"--unshare-net".to_string()));
        assert!(rw_args
            .windows(3)
            .any(|w| w == ["--bind", proj.to_string_lossy().as_ref(), proj.to_string_lossy().as_ref()]));

        #[cfg(target_os = "linux")]
        if find_in_path("bwrap").is_some() {
            let (prog, args) = sandbox_command(
                "echo hi",
                &proj,
                SandboxPreset::WorkspaceWrite,
                false,
                &hidden,
            )
            .unwrap();
            assert!(prog.ends_with("bwrap"));
            assert!(args.contains(&"--unshare-net".to_string()));

            // Actually run a confined WorkspaceWrite command with bwrap when available & permitted.
            let write_in_proj = sandbox_command(
                &format!("echo ok > {}", proj.join("allowed.txt").display()),
                &proj,
                SandboxPreset::WorkspaceWrite,
                false,
                &[],
            )
            .unwrap();
            if let Ok(out) = std::process::Command::new(&write_in_proj.0)
                .args(&write_in_proj.1)
                .output()
            {
                if out.status.success() {
                    assert_eq!(
                        fs::read_to_string(proj.join("allowed.txt")).unwrap().trim(),
                        "ok"
                    );
                    let ro = sandbox_command(
                        &format!("touch {}", proj.join("blocked.txt").display()),
                        &proj,
                        SandboxPreset::ReadOnly,
                        false,
                        &[],
                    )
                    .unwrap();
                    let ro_out = std::process::Command::new(&ro.0)
                        .args(&ro.1)
                        .output()
                        .unwrap();
                    assert!(!ro_out.status.success());
                    assert!(!proj.join("blocked.txt").exists());
                }
            }
        }

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn is_protected_handles_relative_and_home_dotenv_without_cwd() {
        let root = make_temp_dir("rel");
        let fake_home = root.join("home");
        let proj = fake_home.join("repo");
        fs::create_dir_all(&proj).unwrap();

        assert!(is_protected(
            Path::new("../.env.secret"),
            None,
            Some(&fake_home),
            Some(&proj)
        ));
        assert!(is_protected(
            &fake_home.join(".env.new"),
            None,
            Some(&fake_home),
            None
        ));
        assert!(!is_protected(
            Path::new(".env.local"),
            None,
            Some(&fake_home),
            Some(&proj)
        ));

        let _ = fs::remove_dir_all(&root);
    }

    #[test]
    fn seatbelt_profile_generation() {
        let cwd = Path::new("/Users/dev/project");
        let hidden = vec![
            PathBuf::from("/Users/dev/.ssh"),
            PathBuf::from("/Users/dev/.env"),
        ];
        let ro = build_seatbelt_profile(cwd, SandboxPreset::ReadOnly, false, &hidden);
        assert!(ro.contains("(deny file-write*)"));
        assert!(!ro.contains("(allow file-write*"));
        assert!(ro.contains("(deny network*)"));
        assert!(ro.contains("(deny file-read* file-write* (subpath \"/Users/dev/.ssh\"))"));
        assert!(ro.contains("(deny file-read* file-write* (literal \"/Users/dev/.env\"))"));

        let rw = build_seatbelt_profile(cwd, SandboxPreset::WorkspaceWrite, true, &hidden);
        assert!(rw.contains("(allow file-write* (subpath \"/Users/dev/project\")"));
        assert!(rw.contains("(subpath \"/tmp\")"));
        assert!(!rw.contains("(deny network*)"));
    }
}
