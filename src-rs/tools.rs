use crate::brand::SKILL_BS_LOCAL_MD;
use crate::config::{BsConfig, ModeDef, PermissionPolicy, SandboxPreset, get_key, is_strict, paths, preset_for};
use crate::guard::{analyze_command, match_allow_rules, match_deny_rules};
use crate::llm::http_post_json;
use crate::providers::OPENROUTER_BASE;
use crate::sandbox::{hidden_paths, is_protected, sandbox_command, sanitized_env};
use globset::GlobBuilder;
use ignore::WalkBuilder;
use regex::RegexBuilder;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use similar::{ChangeTag, TextDiff};
use std::collections::BTreeSet;
use std::fs;
use std::future::Future;
use std::path::{Path, PathBuf};
use std::pin::Pin;
use std::process::Stdio;
use std::sync::Arc;
use std::time::Duration;
use tokio::sync::Mutex;

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct TodoItem {
    pub id: String,
    pub content: String,
    pub status: String,
    #[serde(default)]
    pub priority: Option<String>,
}

#[derive(Clone, Debug)]
pub struct SkillInfo {
    pub name: String,
    pub description: String,
    pub source: String,
    pub path: Option<PathBuf>,
    pub content: String,
}

#[derive(Clone, Debug)]
pub struct ApprovalRequest {
    pub tool: String,
    pub kind: String, // "shell" | "edit" | "web" | "network"
    pub target: String,
    pub preview: Option<String>,
    pub reasons: Vec<String>,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ApprovalDecision {
    AllowOnce,
    AllowAlways,
    Deny,
}

pub type ApprovalCallback = Arc<
    dyn Fn(ApprovalRequest) -> Pin<Box<dyn Future<Output = ApprovalDecision> + Send>> + Send + Sync,
>;

#[derive(Clone)]
pub struct ToolContext {
    pub cwd: PathBuf,
    pub cfg: BsConfig,
    pub mode: ModeDef,
    pub tool_network: bool,
    pub allowed_tools: Option<BTreeSet<String>>,
    pub disallowed_tools: BTreeSet<String>,
    pub hidden: Vec<PathBuf>,
    pub todos: Arc<Mutex<Vec<TodoItem>>>,
    pub session_allows: Arc<Mutex<Vec<String>>>,
    pub session_network_allowed: Arc<Mutex<bool>>,
    pub approval_cb: Option<ApprovalCallback>,
}

impl ToolContext {
    pub fn new(cwd: PathBuf, cfg: BsConfig, mode: ModeDef, approval_cb: Option<ApprovalCallback>) -> Self {
        let user_home = dirs::home_dir();
        let hidden = hidden_paths(user_home.as_deref(), Some(&paths().home), Some(&cwd));
        let tool_network = cfg.tool_network;
        Self {
            cwd,
            cfg,
            mode,
            tool_network,
            allowed_tools: None,
            disallowed_tools: BTreeSet::new(),
            hidden,
            todos: Arc::new(Mutex::new(Vec::new())),
            session_allows: Arc::new(Mutex::new(Vec::new())),
            session_network_allowed: Arc::new(Mutex::new(false)),
            approval_cb,
        }
    }
}

pub fn web_tools_on(cfg: &BsConfig) -> bool {
    if is_strict(&cfg.sandbox) {
        return false;
    }
    cfg.web_tools.unwrap_or_else(|| {
        matches!(cfg.provider.as_str(), "openrouter" | "opencode" | "opencode-go")
    })
}

pub fn list_skills(cwd: &Path, include_agents: bool) -> Vec<SkillInfo> {
    let mut out = Vec::new();
    let mut seen = BTreeSet::new();

    let mut add_dir = |dir: PathBuf, src: &str| {
        let Ok(rd) = fs::read_dir(&dir) else { return };
        for ent in rd.flatten() {
            let sd = ent.path();
            let sm = sd.join("SKILL.md");
            if !sm.is_file() {
                continue;
            }
            let Ok(text) = fs::read_to_string(&sm) else { continue };
            let name = extract_frontmatter(&text, "name")
                .unwrap_or_else(|| ent.file_name().to_string_lossy().to_string());
            if !seen.insert(name.clone()) {
                continue;
            }
            let description = extract_frontmatter(&text, "description").unwrap_or_default();
            out.push(SkillInfo {
                name,
                description,
                source: src.into(),
                path: Some(sm),
                content: text,
            });
        }
    };

    add_dir(cwd.join(".bs").join("skills"), "project");
    if include_agents {
        add_dir(cwd.join(".agents").join("skills"), "project-agents");
    }
    add_dir(paths().user_skills, "user");
    if include_agents {
        if let Some(h) = dirs::home_dir() {
            add_dir(h.join(".agents").join("skills"), "agents");
        }
    }
    if seen.insert("bs-local".into()) {
        out.push(SkillInfo {
            name: "bs-local".into(),
            description: extract_frontmatter(SKILL_BS_LOCAL_MD, "description")
                .unwrap_or_else(|| "Configure local LLM servers cleanly with BS".into()),
            source: "bundled".into(),
            path: None,
            content: SKILL_BS_LOCAL_MD.to_string(),
        });
    }
    out
}

fn extract_frontmatter(md: &str, key: &str) -> Option<String> {
    let rest = md.strip_prefix("---")?.trim_start_matches(['\r', '\n']);
    let end = rest.find("\n---")?;
    let yaml_text = &rest[..end];
    if let Ok(Value::Object(map)) = serde_yaml::from_str::<Value>(yaml_text) {
        return map.get(key).and_then(|v| v.as_str()).map(|s| s.trim().to_string());
    }
    None
}

pub fn builtin_tool_schemas(ctx: &ToolContext) -> Vec<Value> {
    let mut tools = vec![
        json!({
            "type": "function",
            "function": {
                "name": "read",
                "description": "Read a file from the workspace with optional 1-based offset and limit.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "path": { "type": "string", "description": "File path (relative to cwd or absolute)" },
                        "file_path": { "type": "string", "description": "Alias for path" },
                        "offset": { "type": "integer", "description": "1-based start line" },
                        "limit": { "type": "integer", "description": "Maximum lines to return" }
                    }
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "write",
                "description": "Create or overwrite a file in the workspace.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "path": { "type": "string" },
                        "file_path": { "type": "string" },
                        "content": { "type": "string" }
                    },
                    "required": ["content"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "edit",
                "description": "Replace exact text inside a file.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "path": { "type": "string" },
                        "file_path": { "type": "string" },
                        "old_string": { "type": "string" },
                        "new_string": { "type": "string" },
                        "replace_all": { "type": "boolean" }
                    },
                    "required": ["old_string", "new_string"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "apply_patch",
                "description": "Apply a structured patch (*** Begin Patch ... *** End Patch).",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "patch": { "type": "string" }
                    },
                    "required": ["patch"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "glob",
                "description": "Find files matching a glob pattern inside the workspace.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "pattern": { "type": "string" },
                        "path": { "type": "string" }
                    },
                    "required": ["pattern"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "grep",
                "description": "Search file contents with regex in the workspace.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "pattern": { "type": "string" },
                        "path": { "type": "string" },
                        "glob": { "type": "string" },
                        "case_insensitive": { "type": "boolean" },
                        "limit": { "type": "integer" }
                    },
                    "required": ["pattern"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "list_dir",
                "description": "List files and directories at a path.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "path": { "type": "string" }
                    }
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "bash",
                "description": "Execute a shell command in the workspace.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "command": { "type": "string" },
                        "timeout_ms": { "type": "integer" },
                        "working_directory": { "type": "string" }
                    },
                    "required": ["command"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "todo_write",
                "description": "Replace the session task checklist.",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "todos": {
                            "type": "array",
                            "items": {
                                "type": "object",
                                "properties": {
                                    "id": { "type": "string" },
                                    "content": { "type": "string" },
                                    "status": { "type": "string" },
                                    "priority": { "type": "string" }
                                },
                                "required": ["id", "content", "status"]
                            }
                        }
                    },
                    "required": ["todos"]
                }
            }
        }),
        json!({
            "type": "function",
            "function": {
                "name": "skill",
                "description": "Load a skill's SKILL.md instructions by name (or omit name to list skills).",
                "parameters": {
                    "type": "object",
                    "properties": {
                        "name": { "type": "string" }
                    }
                }
            }
        }),
    ];

    if web_tools_on(&ctx.cfg) {
        tools.push(json!({
            "type": "function",
            "function": {
                "name": "web_search",
                "description": "Search public web information via OpenRouter.",
                "parameters": {
                    "type": "object",
                    "properties": { "query": { "type": "string" } },
                    "required": ["query"]
                }
            }
        }));
        tools.push(json!({
            "type": "function",
            "function": {
                "name": "web_fetch",
                "description": "Fetch text content from a public URL.",
                "parameters": {
                    "type": "object",
                    "properties": { "url": { "type": "string" } },
                    "required": ["url"]
                }
            }
        }));
    }

    tools.retain(|t| {
        let name = t.get("function").and_then(|f| f.get("name")).and_then(|s| s.as_str()).unwrap_or("");
        if ctx.disallowed_tools.contains(name) {
            return false;
        }
        if let Some(ref allow) = ctx.allowed_tools {
            return allow.contains(name);
        }
        true
    });
    tools
}

pub fn resolve_user_path(ctx: &ToolContext, raw: &str) -> PathBuf {
    let p = PathBuf::from(raw);
    if p.is_absolute() {
        p
    } else {
        ctx.cwd.join(p)
    }
}

fn check_protected(ctx: &ToolContext, p: &Path) -> Result<(), String> {
    let uh = dirs::home_dir();
    if is_protected(p, Some(&paths().home), uh.as_deref(), Some(&ctx.cwd)) {
        return Err(format!("access denied: {} is protected", p.display()));
    }
    Ok(())
}

pub fn diff_summary(rel: &str, before: &str, after: &str, created: bool) -> (usize, usize, String) {
    let diff = TextDiff::from_lines(before, after);
    let mut added = 0usize;
    let mut removed = 0usize;
    let mut lines = Vec::new();
    for change in diff.iter_all_changes() {
        match change.tag() {
            ChangeTag::Delete => {
                removed += 1;
                if lines.len() < 40 {
                    lines.push(format!("- {}", change.value().trim_end_matches('\n')));
                }
            }
            ChangeTag::Insert => {
                added += 1;
                if lines.len() < 40 {
                    lines.push(format!("+ {}", change.value().trim_end_matches('\n')));
                }
            }
            ChangeTag::Equal => {}
        }
    }
    let header = if created {
        format!("Created {rel} ({added} lines)")
    } else if added == 0 && removed == 0 {
        format!("Wrote {rel} (no changes)")
    } else {
        format!("Updated {rel} (+{added}/-{removed})")
    };
    if lines.is_empty() {
        (added, removed, header)
    } else {
        (added, removed, format!("{header}\n{}", lines.join("\n")))
    }
}

async fn authorize_tool(ctx: &ToolContext, tool: &str, arg: &str, kind: &str, preview: Option<String>, reasons: Vec<String>) -> Result<(), String> {
    if let Some(rule) = match_deny_rules(&ctx.cfg.permissions.deny, tool, arg, &ctx.cwd) {
        return Err(format!("blocked by deny rule: {rule}"));
    }
    let allow_session = ctx.session_allows.lock().await.clone();
    if match_allow_rules(&ctx.cfg.permissions.allow, tool, arg, &ctx.cwd).is_some()
        || match_allow_rules(&allow_session, tool, arg, &ctx.cwd).is_some()
    {
        return Ok(());
    }
    let preset = preset_for(&ctx.mode, &ctx.cfg.sandbox);
    if kind == "edit" && preset == SandboxPreset::ReadOnly {
        return Err("rejected: read-only/plan mode forbids edits".to_string());
    }
    let needs_ask = match ctx.mode.permission {
        PermissionPolicy::Allow => kind == "network" || !reasons.is_empty(),
        PermissionPolicy::Ask => true,
        PermissionPolicy::Reject => return Err(format!("declined by {} mode", ctx.mode.id)),
    };
    if !needs_ask {
        return Ok(());
    }
    let Some(cb) = &ctx.approval_cb else {
        return Err("approval required (declined in non-interactive mode)".to_string());
    };
    let decision = cb(ApprovalRequest {
        tool: tool.to_string(),
        kind: kind.to_string(),
        target: arg.to_string(),
        preview,
        reasons,
    })
    .await;
    match decision {
        ApprovalDecision::AllowOnce => Ok(()),
        ApprovalDecision::AllowAlways => {
            if kind == "network" {
                *ctx.session_network_allowed.lock().await = true;
            } else {
                let rule = match tool {
                    "bash" | "shell" | "run_command" => {
                        let first = arg.split_whitespace().next().unwrap_or("");
                        if first.is_empty() { "Bash".to_string() } else { format!("Bash({first}:*)") }
                    }
                    _ => tool.to_string(),
                };
                ctx.session_allows.lock().await.push(rule);
            }
            Ok(())
        }
        ApprovalDecision::Deny => Err("declined by user".to_string()),
    }
}

pub async fn run_builtin_tool(ctx: &ToolContext, name: &str, args: &Value) -> Result<String, String> {
    let norm = match name {
        "str_replace" | "str_replace_editor" => "edit",
        "shell" | "run_command" => "bash",
        "ls" => "list_dir",
        other => other,
    };
    if ctx.disallowed_tools.contains(norm) {
        return Err(format!("tool {norm} is disallowed"));
    }
    if let Some(ref allow) = ctx.allowed_tools {
        if !allow.contains(norm) {
            return Err(format!("tool {norm} is not in allowed_tools"));
        }
    }

    match norm {
        "read" => {
            let raw = args
                .get("path")
                .or_else(|| args.get("file_path"))
                .and_then(|s| s.as_str())
                .ok_or("read requires path")?;
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            let text = fs::read_to_string(&abs).map_err(|e| format!("read {}: {e}", abs.display()))?;
            let offset = args.get("offset").and_then(|n| n.as_u64()).unwrap_or(1).max(1) as usize;
            let limit = args.get("limit").and_then(|n| n.as_u64()).unwrap_or(2000) as usize;
            let lines: Vec<&str> = text.lines().collect();
            let start = (offset - 1).min(lines.len());
            let end = (start + limit).min(lines.len());
            let mut out = String::new();
            for (idx, line) in lines[start..end].iter().enumerate() {
                use std::fmt::Write;
                let _ = writeln!(&mut out, "{:>5} | {line}", start + idx + 1);
            }
            if end < lines.len() {
                out.push_str(&format!("... ({} more lines)\n", lines.len() - end));
            }
            Ok(out)
        }
        "write" => {
            let raw = args
                .get("path")
                .or_else(|| args.get("file_path"))
                .and_then(|s| s.as_str())
                .ok_or("write requires path")?;
            let content = args.get("content").and_then(|s| s.as_str()).ok_or("write requires content")?;
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            let before = fs::read_to_string(&abs).ok();
            let preview: String = content.lines().take(6).collect::<Vec<_>>().join("\n");
            authorize_tool(ctx, "write", raw, "edit", Some(preview), vec!["writes file".into()]).await?;
            if let Some(parent) = abs.parent() {
                fs::create_dir_all(parent).map_err(|e| e.to_string())?;
            }
            fs::write(&abs, content).map_err(|e| format!("write {}: {e}", abs.display()))?;
            let rel = abs.strip_prefix(&ctx.cwd).unwrap_or(&abs).display().to_string();
            let (_, _, msg) = diff_summary(&rel, before.as_deref().unwrap_or(""), content, before.is_none());
            Ok(msg)
        }
        "edit" => {
            let raw = args
                .get("path")
                .or_else(|| args.get("file_path"))
                .and_then(|s| s.as_str())
                .ok_or("edit requires path")?;
            let old_s = args.get("old_string").or_else(|| args.get("old_str")).and_then(|s| s.as_str()).ok_or("edit requires old_string")?;
            let new_s = args.get("new_string").or_else(|| args.get("new_str")).and_then(|s| s.as_str()).ok_or("edit requires new_string")?;
            let replace_all = args.get("replace_all").and_then(|b| b.as_bool()).unwrap_or(false);
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            let before = fs::read_to_string(&abs).map_err(|e| format!("edit {}: {e}", abs.display()))?;
            if !before.contains(old_s) {
                return Err(format!("old_string not found in {}", abs.display()));
            }
            let preview = format!("- {old_s}\n+ {new_s}");
            authorize_tool(ctx, "edit", raw, "edit", Some(preview.chars().take(600).collect()), vec!["edits file".into()]).await?;
            let after = if replace_all {
                before.replace(old_s, new_s)
            } else {
                before.replacen(old_s, new_s, 1)
            };
            fs::write(&abs, &after).map_err(|e| e.to_string())?;
            let rel = abs.strip_prefix(&ctx.cwd).unwrap_or(&abs).display().to_string();
            let (_, _, msg) = diff_summary(&rel, &before, &after, false);
            Ok(msg)
        }
        "apply_patch" => {
            let patch = args.get("patch").and_then(|s| s.as_str()).ok_or("apply_patch requires patch")?;
            apply_structured_patch(ctx, patch).await
        }
        "glob" => {
            let pattern = args.get("pattern").and_then(|s| s.as_str()).ok_or("glob requires pattern")?;
            let base = args
                .get("path")
                .and_then(|s| s.as_str())
                .map(|p| resolve_user_path(ctx, p))
                .unwrap_or_else(|| ctx.cwd.clone());
            check_protected(ctx, &base)?;
            let glob = GlobBuilder::new(pattern).literal_separator(false).build().map_err(|e| e.to_string())?.compile_matcher();
            let mut hits = Vec::new();
            for ent in WalkBuilder::new(&base).hidden(false).git_ignore(true).build().flatten() {
                let p = ent.path();
                if p.is_file() {
                    if let Ok(rel) = p.strip_prefix(&base) {
                        if glob.is_match(rel) || glob.is_match(p) {
                            if check_protected(ctx, p).is_ok() {
                                hits.push(rel.display().to_string());
                                if hits.len() >= 500 { break; }
                            }
                        }
                    }
                }
            }
            hits.sort();
            Ok(if hits.is_empty() { "(no matches)".into() } else { hits.join("\n") })
        }
        "grep" => {
            let pattern = args.get("pattern").and_then(|s| s.as_str()).ok_or("grep requires pattern")?;
            let base = args
                .get("path")
                .and_then(|s| s.as_str())
                .map(|p| resolve_user_path(ctx, p))
                .unwrap_or_else(|| ctx.cwd.clone());
            check_protected(ctx, &base)?;
            let ci = args.get("case_insensitive").and_then(|b| b.as_bool()).unwrap_or(false);
            let limit = args.get("limit").and_then(|n| n.as_u64()).unwrap_or(200) as usize;
            let re = RegexBuilder::new(pattern).case_insensitive(ci).build().map_err(|e| e.to_string())?;
            let glob_matcher = match args.get("glob").and_then(|s| s.as_str()) {
                Some(g) if !g.is_empty() => Some(GlobBuilder::new(g).build().map_err(|e| e.to_string())?.compile_matcher()),
                _ => None,
            };
            let mut out = Vec::new();
            for ent in WalkBuilder::new(&base).hidden(false).git_ignore(true).build().flatten() {
                let p = ent.path();
                if !p.is_file() || check_protected(ctx, p).is_err() { continue; }
                let rel = p.strip_prefix(&base).unwrap_or(p);
                if let Some(ref gm) = glob_matcher {
                    if !gm.is_match(rel) && !gm.is_match(p) { continue; }
                }
                let Ok(bytes) = fs::read(p) else { continue };
                if bytes.len() > 2_000_000 || bytes.iter().take(512).any(|&b| b == 0) { continue; }
                let text = String::from_utf8_lossy(&bytes);
                for (i, line) in text.lines().enumerate() {
                    if re.is_match(line) {
                        out.push(format!("{}:{}: {}", rel.display(), i + 1, line.trim_end()));
                        if out.len() >= limit { break; }
                    }
                }
                if out.len() >= limit { break; }
            }
            Ok(if out.is_empty() { "(no matches)".into() } else { out.join("\n") })
        }
        "list_dir" => {
            let base = args
                .get("path")
                .and_then(|s| s.as_str())
                .map(|p| resolve_user_path(ctx, p))
                .unwrap_or_else(|| ctx.cwd.clone());
            check_protected(ctx, &base)?;
            let mut rows = Vec::new();
            for ent in fs::read_dir(&base).map_err(|e| e.to_string())?.flatten() {
                if check_protected(ctx, &ent.path()).is_err() { continue; }
                let n = ent.file_name().to_string_lossy().to_string();
                let is_dir = ent.file_type().map(|t| t.is_dir()).unwrap_or(false);
                rows.push(if is_dir { format!("{n}/") } else { n });
            }
            rows.sort();
            Ok(rows.join("\n"))
        }
        "bash" => {
            let cmd = args.get("command").and_then(|s| s.as_str()).ok_or("bash requires command")?;
            let timeout_ms = args.get("timeout_ms").and_then(|n| n.as_u64()).unwrap_or(120_000);
            let run_cwd = args
                .get("working_directory")
                .and_then(|s| s.as_str())
                .filter(|s| !s.is_empty())
                .map(|s| resolve_user_path(ctx, s))
                .unwrap_or_else(|| ctx.cwd.clone());
            let analysis = analyze_command(cmd);
            let mut reasons = Vec::new();
            reasons.extend(analysis.destructive.iter().cloned());
            reasons.extend(analysis.privileged.iter().cloned());
            reasons.extend(analysis.unknown.iter().cloned());
            let net_session = *ctx.session_network_allowed.lock().await;
            let allow_net = ctx.tool_network || net_session;
            if !analysis.network.is_empty() && !allow_net {
                if is_strict(&ctx.cfg.sandbox) {
                    return Err("strict sandbox blocks network commands".to_string());
                }
                reasons.extend(analysis.network.iter().cloned());
            }
            let kind = if !analysis.network.is_empty() && !allow_net { "network" } else { "shell" };
            authorize_tool(ctx, "bash", cmd, kind, Some(cmd.to_string()), reasons).await?;

            let net_now = ctx.tool_network || *ctx.session_network_allowed.lock().await || !analysis.network.is_empty();
            let effective_net = net_now && !is_strict(&ctx.cfg.sandbox);
            let preset = preset_for(&ctx.mode, &ctx.cfg.sandbox);
            let (prog, argv) = sandbox_command(cmd, &run_cwd, preset, effective_net, &ctx.hidden)?;
            let mut c = tokio::process::Command::new(&prog);
            c.args(&argv)
                .current_dir(&run_cwd)
                .env_clear()
                .envs(sanitized_env())
                .stdin(Stdio::null())
                .stdout(Stdio::piped())
                .stderr(Stdio::piped());
            let child = c.spawn().map_err(|e| format!("spawn {prog}: {e}"))?;
            let out = tokio::time::timeout(Duration::from_millis(timeout_ms), child.wait_with_output())
                .await
                .map_err(|_| format!("command timed out after {timeout_ms}ms"))?
                .map_err(|e| format!("wait {prog}: {e}"))?;
            let mut combined = String::from_utf8_lossy(&out.stdout).to_string();
            let err_s = String::from_utf8_lossy(&out.stderr);
            if !err_s.is_empty() {
                if !combined.is_empty() && !combined.ends_with('\n') {
                    combined.push('\n');
                }
                combined.push_str(&err_s);
            }
            let code = out.status.code().unwrap_or(-1);
            if combined.len() > 32_000 {
                combined.truncate(combined.floor_char_boundary(32_000));
                combined.push_str("\n... [output truncated at 32KB]");
            }
            if code != 0 {
                Ok(format!("[exit {code}]\n{combined}"))
            } else {
                Ok(combined)
            }
        }
        "todo_write" => {
            let items: Vec<TodoItem> = serde_json::from_value(args.get("todos").cloned().unwrap_or(json!([])))
                .map_err(|e| format!("invalid todos: {e}"))?;
            *ctx.todos.lock().await = items.clone();
            Ok(format!("updated {} todo item(s)", items.len()))
        }
        "skill" => {
            let skills = list_skills(&ctx.cwd, ctx.cfg.agents_skills);
            if let Some(q) = args.get("name").and_then(|s| s.as_str()).filter(|s| !s.is_empty()) {
                if let Some(sk) = skills.iter().find(|s| s.name == q) {
                    return Ok(sk.content.clone());
                }
                return Err(format!("unknown skill {q}"));
            }
            Ok(skills.iter().map(|s| format!("{}: {}", s.name, s.description)).collect::<Vec<_>>().join("\n"))
        }
        "web_search" => {
            if !web_tools_on(&ctx.cfg) {
                return Err("web_search is disabled".into());
            }
            let q = args.get("query").and_then(|s| s.as_str()).ok_or("web_search requires query")?;
            authorize_tool(ctx, "web_search", q, "web", Some(q.to_string()), vec!["web_search".into()]).await?;
            let key = get_key("openrouter", &ctx.cfg).ok_or("openrouter key missing for web_search")?;
            let model = if ctx.cfg.web_model.is_empty() {
                "poolside/laguna-s-2.1:free:online".to_string()
            } else if ctx.cfg.web_model.ends_with(":online") {
                ctx.cfg.web_model.clone()
            } else {
                format!("{}:online", ctx.cfg.web_model)
            };
            let auth = format!("Bearer {key}");
            let body = json!({
                "model": model,
                "messages": [{ "role": "user", "content": q }]
            });
            let resp = http_post_json(&format!("{OPENROUTER_BASE}/chat/completions"), &[("authorization", &auth)], &body, 30_000).await?;
            let ans = resp.get("choices").and_then(|c| c.get(0)).and_then(|c| c.get("message")).and_then(|m| m.get("content")).and_then(|s| s.as_str()).unwrap_or("(no answer)");
            Ok(ans.to_string())
        }
        "web_fetch" => {
            if !web_tools_on(&ctx.cfg) {
                return Err("web_fetch is disabled".into());
            }
            let u = args.get("url").and_then(|s| s.as_str()).ok_or("web_fetch requires url")?;
            if is_blocked_web_fetch_url(u) {
                return Err("web_fetch requires a public http:// or https:// URL".into());
            }
            authorize_tool(ctx, "web_fetch", u, "web", Some(u.to_string()), vec!["web_fetch".into()]).await?;
            let txt = crate::llm::http_get_text(u, None, 15_000).await?;
            Ok(txt.chars().take(24_000).collect())
        }
        other => Err(format!("unknown tool {other}")),
    }
}

async fn apply_structured_patch(ctx: &ToolContext, patch: &str) -> Result<String, String> {
    let mut results = Vec::new();
    let lines: Vec<&str> = patch.lines().collect();
    let mut i = 0;
    while i < lines.len() {
        let line = lines[i];
        if let Some(file) = line.strip_prefix("*** Add File: ") {
            let raw = file.trim();
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            i += 1;
            let mut content = Vec::new();
            while i < lines.len() && !lines[i].starts_with("*** ") {
                if let Some(s) = lines[i].strip_prefix('+') {
                    content.push(s);
                }
                i += 1;
            }
            let text = content.join("\n") + "\n";
            authorize_tool(ctx, "apply_patch", raw, "edit", Some(raw.into()), vec!["creates file".into()]).await?;
            if let Some(p) = abs.parent() { fs::create_dir_all(p).map_err(|e| e.to_string())?; }
            fs::write(&abs, &text).map_err(|e| e.to_string())?;
            results.push(format!("Created {raw}"));
            continue;
        }
        if let Some(file) = line.strip_prefix("*** Delete File: ") {
            let raw = file.trim();
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            authorize_tool(ctx, "apply_patch", raw, "edit", Some(raw.into()), vec!["deletes file".into()]).await?;
            fs::remove_file(&abs).map_err(|e| e.to_string())?;
            results.push(format!("Deleted {raw}"));
            i += 1;
            continue;
        }
        if let Some(file) = line.strip_prefix("*** Update File: ") {
            let raw = file.trim();
            let abs = resolve_user_path(ctx, raw);
            check_protected(ctx, &abs)?;
            let mut text = fs::read_to_string(&abs).map_err(|e| format!("read {raw}: {e}"))?;
            i += 1;
            let mut hunks = Vec::new();
            while i < lines.len() && !lines[i].starts_with("*** ") {
                if lines[i].starts_with("@@") {
                    i += 1;
                    let mut old_lines = Vec::new();
                    let mut new_lines = Vec::new();
                    while i < lines.len() && !lines[i].starts_with("@@") && !lines[i].starts_with("*** ") {
                        let l = lines[i];
                        if let Some(r) = l.strip_prefix(' ') { old_lines.push(r); new_lines.push(r); }
                        else if let Some(r) = l.strip_prefix('-') { old_lines.push(r); }
                        else if let Some(r) = l.strip_prefix('+') { new_lines.push(r); }
                        i += 1;
                    }
                    hunks.push((old_lines.join("\n"), new_lines.join("\n")));
                } else {
                    i += 1;
                }
            }
            authorize_tool(ctx, "apply_patch", raw, "edit", Some(raw.into()), vec!["patches file".into()]).await?;
            for (old_s, new_s) in hunks {
                if !old_s.is_empty() && text.contains(&old_s) {
                    text = text.replacen(&old_s, &new_s, 1);
                }
            }
            fs::write(&abs, &text).map_err(|e| e.to_string())?;
            results.push(format!("Updated {raw}"));
            continue;
        }
        i += 1;
    }
    Ok(if results.is_empty() { "patch applied".into() } else { results.join("\n") })
}

fn is_blocked_ipv4(ip: std::net::Ipv4Addr) -> bool {
    let o = ip.octets();
    ip.is_loopback()
        || ip.is_private()
        || ip.is_link_local()
        || ip.is_unspecified()
        || ip.is_multicast()
        || ip.is_broadcast()
        || o[0] == 0
        || (o[0] == 100 && (64..=127).contains(&o[1]))
}

pub fn is_blocked_web_fetch_url(raw: &str) -> bool {
    let Ok(u) = url::Url::parse(raw) else {
        return true;
    };
    if u.scheme() != "http" && u.scheme() != "https" {
        return true;
    }
    let Some(host) = u.host_str() else {
        return true;
    };
    if crate::local_opt::is_private_peer_url(Some(raw)) {
        return true;
    }
    let h = host.trim_start_matches('[').trim_end_matches(']').to_ascii_lowercase();
    if h.is_empty() || h == "metadata.google.internal" || h.ends_with(".internal") {
        return true;
    }
    if let Ok(ip) = h.parse::<std::net::Ipv4Addr>() {
        return is_blocked_ipv4(ip);
    }
    if let Ok(ip6) = h.parse::<std::net::Ipv6Addr>() {
        if let Some(v4) = ip6.to_ipv4_mapped() {
            return is_blocked_ipv4(v4);
        }
        let seg0 = ip6.segments()[0];
        return ip6.is_loopback()
            || ip6.is_unspecified()
            || ip6.is_multicast()
            || (seg0 & 0xfe00) == 0xfc00
            || (seg0 & 0xffc0) == 0xfe80;
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn web_fetch_blocks_private_and_metadata_urls() {
        assert!(!is_blocked_web_fetch_url("https://docs.rs/tokio"));
        assert!(is_blocked_web_fetch_url("file:///etc/passwd"));
        assert!(is_blocked_web_fetch_url("http://127.0.0.1:8080/"));
        assert!(is_blocked_web_fetch_url("http://169.254.169.254/latest/meta-data/"));
        assert!(is_blocked_web_fetch_url("http://[::1]:8080/"));
        assert!(is_blocked_web_fetch_url("http://[fe80::1]/"));
        assert!(is_blocked_web_fetch_url("http://[::ffff:127.0.0.1]/"));
        assert!(is_blocked_web_fetch_url("http://metadata.google.internal/"));
    }
}
