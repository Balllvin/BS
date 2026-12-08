use std::fs;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{Duration, SystemTime};

#[derive(Clone, Debug)]
pub struct WorktreeEntry {
    pub path: PathBuf,
    pub head: String,
    pub branch: String,
}

fn git_root(cwd: &Path) -> Result<PathBuf, String> {
    let out = Command::new("git")
        .args(["rev-parse", "--show-toplevel"])
        .current_dir(cwd)
        .output()
        .map_err(|e| format!("git failed: {e}"))?;
    if !out.status.success() {
        return Err("not inside a git repository".to_string());
    }
    Ok(PathBuf::from(String::from_utf8_lossy(&out.stdout).trim()))
}

fn worktree_base(repo_root: &Path) -> PathBuf {
    let name = repo_root
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("repo");
    repo_root
        .parent()
        .unwrap_or(repo_root)
        .join(format!("{name}-worktrees"))
}

pub fn list_worktrees(cwd: &Path) -> Result<Vec<WorktreeEntry>, String> {
    let root = git_root(cwd)?;
    let out = Command::new("git")
        .args(["worktree", "list", "--porcelain"])
        .current_dir(&root)
        .output()
        .map_err(|e| format!("git worktree list failed: {e}"))?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    let text = String::from_utf8_lossy(&out.stdout);
    let mut res = Vec::new();
    let mut path = None;
    let mut head = String::new();
    let mut branch = String::new();
    for line in text.lines().chain(std::iter::once("")) {
        if line.is_empty() {
            if let Some(p) = path.take() {
                res.push(WorktreeEntry {
                    path: PathBuf::from(p),
                    head: std::mem::take(&mut head),
                    branch: std::mem::take(&mut branch),
                });
            }
            continue;
        }
        if let Some(rest) = line.strip_prefix("worktree ") {
            path = Some(rest.to_string());
        } else if let Some(rest) = line.strip_prefix("HEAD ") {
            head = rest.to_string();
        } else if let Some(rest) = line.strip_prefix("branch ") {
            branch = rest.strip_prefix("refs/heads/").unwrap_or(rest).to_string();
        }
    }
    Ok(res)
}

pub fn create_worktree(cwd: &Path, name: Option<&str>, base_ref: Option<&str>) -> Result<WorktreeEntry, String> {
    let root = git_root(cwd)?;
    let base = worktree_base(&root);
    fs::create_dir_all(&base).map_err(|e| format!("mkdir {}: {e}", base.display()))?;
    let slug = match name {
        Some(s) if !s.trim().is_empty() => s.trim().to_string(),
        _ => format!("bs-{}", &uuid::Uuid::new_v4().to_string()[..8]),
    };
    if !slug.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_') {
        return Err(format!("invalid worktree name: {slug}"));
    }
    let dir = base.join(&slug);
    let branch = format!("bs/{slug}");
    let target_ref = base_ref.unwrap_or("HEAD");
    let out = Command::new("git")
        .args(["worktree", "add", "-b", &branch])
        .arg(&dir)
        .arg(target_ref)
        .current_dir(&root)
        .output()
        .map_err(|e| format!("git worktree add: {e}"))?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    Ok(WorktreeEntry {
        path: dir,
        head: target_ref.to_string(),
        branch,
    })
}

pub fn remove_worktree(cwd: &Path, target: &str, force: bool) -> Result<(), String> {
    let root = git_root(cwd)?;
    let mut args = vec!["worktree", "remove"];
    if force {
        args.push("--force");
    }
    args.push(target);
    let out = Command::new("git")
        .args(args)
        .current_dir(&root)
        .output()
        .map_err(|e| format!("git worktree remove: {e}"))?;
    if !out.status.success() {
        return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
    }
    Ok(())
}

pub fn gc_worktrees(cwd: &Path, max_age_hours: u64, dry_run: bool, force: bool) -> Result<Vec<PathBuf>, String> {
    let root = git_root(cwd)?;
    let base = worktree_base(&root);
    let list = list_worktrees(&root)?;
    let cutoff = SystemTime::now()
        .checked_sub(Duration::from_secs(max_age_hours * 3600))
        .unwrap_or(SystemTime::UNIX_EPOCH);
    let mut removed = Vec::new();
    for wt in list {
        if !wt.path.starts_with(&base) {
            continue;
        }
        let mtime = fs::metadata(&wt.path)
            .and_then(|m| m.modified())
            .unwrap_or(SystemTime::UNIX_EPOCH);
        if max_age_hours == 0 || mtime < cutoff {
            if !dry_run {
                remove_worktree(&root, &wt.path.to_string_lossy(), force)?;
            }
            removed.push(wt.path);
        }
    }
    if !dry_run {
        let _ = Command::new("git").args(["worktree", "prune"]).current_dir(&root).output();
    }
    Ok(removed)
}
