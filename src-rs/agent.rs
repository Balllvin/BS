use crate::config::{
    BsConfig, ModeDef, PLAN_GUIDANCE, PermissionPolicy, ensure_home, get_key, get_mode,
    provider_needs_key, resolve_effort,
};
use crate::kvcache::sweep_kv_cache;
use crate::llm::{ChatRequest, LlmErrorCode, StreamDelta, stream_chat};
use crate::local_opt::LiveStats;
use crate::mcp::{McpClient, McpToolDef};
use crate::models::{
    context_window_for, fallback_chain, max_tokens_for, reasoning_for, wire_model,
};
use crate::peers::{TunnelManager, pull_session_from_peers, sync_single_session_to_peers};
use crate::providers::preset;
use crate::ptc::{PtcConfig, PtcRunner, format_run_result, python_available};
use crate::reasoning::{ReasoningKind, resolve_level};
use crate::sessions::{
    ZSTD_MAGIC, append_event, create_session_file, find_session, project_key, read_events,
    reanchor_session_cwd, sessions_root,
};
use crate::subagents::{SubagentPlan, can_delegate, solo_agent, subagent_plan, tool_note};
use crate::tools::{
    ApprovalCallback, ToolContext, builtin_tool_schemas, list_skills, run_builtin_tool,
};
use base64::Engine;
use futures_util::future::join_all;
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::io::Cursor;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio::sync::{Mutex, mpsc};
use uuid::Uuid;

const MAX_IMAGE_BYTES: usize = 8 * 1024 * 1024;
const MAX_DELEGATION_DEPTH: usize = 3;
const MCP_CONNECT_TIMEOUT_MS: u64 = 8_000;
const LLM_TIMEOUT_MS: u64 = 120_000;

#[derive(Clone, Debug)]
pub struct ImageAttachment {
    pub path: Option<PathBuf>,
    pub mime_type: String,
    pub data_b64: String,
    pub bytes: usize,
}

#[derive(Clone, Debug)]
pub enum AgentEvent {
    SessionReady { session_id: String, transport: String },
    ThinkingDelta(String),
    TextDelta(String),
    Stats(LiveStats),
    ToolStart { id: String, name: String, summary: String },
    ToolEnd { id: String, name: String, ok: bool, output: String },
    Notice { text: String, level: String },
    Compacted { before_tokens: usize, after_tokens: usize },
    TurnDone { finish_reason: String, prompt_tokens: u64, completion_tokens: u64 },
}

#[derive(Clone, Debug)]
pub struct TurnOutcome {
    pub session_id: String,
    pub text: String,
    pub thinking: String,
    pub finish_reason: String,
    pub provider_used: String,
    pub model_used: String,
    pub transport: String,
    pub prompt_tokens: u64,
    pub completion_tokens: u64,
    pub steps: usize,
    pub declined: bool,
}

pub struct AgentSession {
    pub session_id: String,
    pub session_file: PathBuf,
    pub cwd: PathBuf,
    pub cfg: BsConfig,
    pub mode: ModeDef,
    pub transport_label: String,
    pub history: Vec<Value>,
    pub last_stats: LiveStats,
    pub total_prompt_tokens: u64,
    pub total_completion_tokens: u64,
    pub turns: usize,
    tunnels: TunnelManager,
    tool_ctx: ToolContext,
    ptc: Option<PtcRunner>,
    mcp_clients: Arc<BTreeMap<String, Arc<Mutex<McpClient>>>>,
    mcp_tools: Arc<BTreeMap<String, (String, String, McpToolDef)>>,
    active_route_provider: Option<String>,
    route_url: String,
    peerd_fingerprint: Option<String>,
    peerd_bearer: Option<String>,
    seq: u64,
    delegation_depth: usize,
    active_subagents: Arc<AtomicUsize>,
    pending_notices: Vec<(String, String)>,
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn sniff_image_mime(buf: &[u8]) -> Option<&'static str> {
    if buf.len() >= 8 && buf[..8] == [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A] {
        return Some("image/png");
    }
    if buf.len() >= 3 && buf[0] == 0xFF && buf[1] == 0xD8 && buf[2] == 0xFF {
        return Some("image/jpeg");
    }
    if buf.len() >= 6 && (&buf[..6] == b"GIF87a" || &buf[..6] == b"GIF89a") {
        return Some("image/gif");
    }
    if buf.len() >= 12 && &buf[..4] == b"RIFF" && &buf[8..12] == b"WEBP" {
        return Some("image/webp");
    }
    None
}

fn ext_image_mime(path: &Path) -> Option<&'static str> {
    let ext = path.extension()?.to_str()?.to_ascii_lowercase();
    match ext.as_str() {
        "png" => Some("image/png"),
        "jpg" | "jpeg" => Some("image/jpeg"),
        "webp" => Some("image/webp"),
        "gif" => Some("image/gif"),
        _ => None,
    }
}

pub fn load_image_attachment(path: &Path, cwd: &Path) -> Result<ImageAttachment, String> {
    let resolved = if let Some(s) = path.to_str() {
        if s == "~" {
            dirs::home_dir().unwrap_or_else(|| cwd.to_path_buf())
        } else if let Some(rest) = s.strip_prefix("~/") {
            dirs::home_dir()
                .map(|h| h.join(rest))
                .unwrap_or_else(|| cwd.join(path))
        } else if path.is_absolute() {
            path.to_path_buf()
        } else {
            cwd.join(path)
        }
    } else if path.is_absolute() {
        path.to_path_buf()
    } else {
        cwd.join(path)
    };

    let meta = fs::metadata(&resolved)
        .map_err(|e| format!("image not accessible {}: {e}", resolved.display()))?;
    if !meta.is_file() {
        return Err(format!("not a file: {}", resolved.display()));
    }
    let size = meta.len() as usize;
    if size == 0 {
        return Err(format!("image file is empty: {}", resolved.display()));
    }
    if size > MAX_IMAGE_BYTES {
        return Err(format!(
            "image too large ({:.1} MB, max {} MB): {}",
            size as f64 / 1_048_576.0,
            MAX_IMAGE_BYTES / 1_048_576,
            resolved.display()
        ));
    }

    let bytes = fs::read(&resolved)
        .map_err(|e| format!("failed to read image {}: {e}", resolved.display()))?;
    let mime_type = sniff_image_mime(&bytes)
        .or_else(|| ext_image_mime(&resolved))
        .ok_or_else(|| {
            format!(
                "unsupported image format (expected PNG, JPEG, WebP, or GIF): {}",
                resolved.display()
            )
        })?
        .to_string();

    let data_b64 = base64::engine::general_purpose::STANDARD.encode(&bytes);
    Ok(ImageAttachment {
        path: Some(resolved),
        mime_type,
        data_b64,
        bytes: bytes.len(),
    })
}

fn approval_policy_label(policy: PermissionPolicy) -> &'static str {
    match policy {
        PermissionPolicy::Ask => "on-request",
        PermissionPolicy::Allow => "never",
        PermissionPolicy::Reject => "reject",
    }
}

fn transport_label_for(provider: &str, cfg: &BsConfig, peerd_fp: &Option<String>) -> String {
    if peerd_fp.is_some() {
        "peerd-tls".to_string()
    } else if cfg
        .providers
        .get(provider)
        .and_then(|p| p.ssh_tunnel.as_ref())
        .is_some()
    {
        "ssh-tunnel".to_string()
    } else {
        "direct".to_string()
    }
}

fn text_of_value(content: &Value) -> String {
    match content {
        Value::String(s) => s.clone(),
        Value::Array(arr) => {
            let mut out = String::new();
            for item in arr {
                if item.get("type").and_then(|v| v.as_str()) == Some("text") {
                    if let Some(t) = item.get("text").and_then(|v| v.as_str()) {
                        out.push_str(t);
                    }
                }
            }
            out
        }
        _ => String::new(),
    }
}

fn reconstruct_history(events: &[Value]) -> (Vec<Value>, usize, u64, u64, u64) {
    let mut failed_turns = BTreeSet::new();
    let mut completed_turns = 0usize;
    let mut max_seq = 0u64;
    let mut total_in = 0u64;
    let mut total_out = 0u64;

    for ev in events {
        if let Some(s) = ev.get("seq").and_then(|v| v.as_u64()) {
            max_seq = max_seq.max(s + 1);
        }
        if ev.get("type").and_then(|v| v.as_str()) == Some("turn/end") {
            let kind = ev
                .get("data")
                .and_then(|d| d.get("reason"))
                .and_then(|r| r.get("kind"))
                .and_then(|v| v.as_str());
            if kind == Some("completed") {
                completed_turns += 1;
            } else if let Some(t) = ev.get("data").and_then(|d| d.get("turn")).and_then(|v| v.as_u64()) {
                failed_turns.insert(t);
            }
        }
    }

    let mut history = Vec::new();
    let mut current_turn = 0u64;

    for ev in events {
        let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
        if ev_type == "turn/start" {
            if let Some(t) = ev.get("data").and_then(|d| d.get("turn")).and_then(|v| v.as_u64()) {
                current_turn = t;
            }
            continue;
        }
        if current_turn > 0 && failed_turns.contains(&current_turn) {
            continue;
        }

        match ev_type {
            "session/compact" => {
                if let Some(summary) = ev
                    .get("data")
                    .and_then(|d| d.get("summary"))
                    .and_then(|v| v.as_str())
                {
                    history.clear();
                    history.push(json!({
                        "role": "user",
                        "content": format!("[Compacted conversation summary]\n{summary}")
                    }));
                }
            }
            "user/message" => {
                let kind = ev
                    .get("data")
                    .and_then(|d| d.get("source"))
                    .and_then(|s| s.get("kind"))
                    .and_then(|v| v.as_str());
                if kind.is_some() && kind != Some("user") {
                    continue;
                }
                if let Some(content) = ev.get("data").and_then(|d| d.get("content")) {
                    let txt = text_of_value(content);
                    if !txt.is_empty() {
                        history.push(json!({
                            "role": "user",
                            "content": txt
                        }));
                    }
                }
            }
            "assistant/message" => {
                if let Some(usage) = ev.get("data").and_then(|d| d.get("usage")) {
                    total_in += usage.get("inputTokens").and_then(|v| v.as_u64()).unwrap_or(0);
                    total_out += usage.get("outputTokens").and_then(|v| v.as_u64()).unwrap_or(0);
                }
                let Some(msg) = ev.get("data").and_then(|d| d.get("message")) else {
                    continue;
                };
                let mut text = msg.get("content").map(text_of_value).unwrap_or_default();
                let mut tool_calls: Vec<Value> = Vec::new();

                if let Some(tcs) = msg.get("tool_calls").and_then(|v| v.as_array()) {
                    for tc in tcs {
                        let id = tc
                            .get("id")
                            .and_then(|v| v.as_str())
                            .unwrap_or("call_0");
                        let func = tc.get("function");
                        let name = func
                            .and_then(|f| f.get("name"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("");
                        let args_str = match func.and_then(|f| f.get("arguments")) {
                            Some(Value::String(s)) => s.clone(),
                            Some(v) => serde_json::to_string(v).unwrap_or_else(|_| "{}".into()),
                            None => "{}".to_string(),
                        };
                        if !name.is_empty() {
                            tool_calls.push(json!({
                                "id": id,
                                "type": "function",
                                "function": { "name": name, "arguments": args_str }
                            }));
                        }
                    }
                }

                if tool_calls.is_empty() {
                    if let Some(items) = msg.get("content").and_then(|v| v.as_array()) {
                        for item in items {
                            let ct = item.get("type").and_then(|v| v.as_str()).unwrap_or("");
                            if ct == "toolCall" || ct == "tool_call" {
                                let id = item
                                    .get("id")
                                    .or_else(|| item.get("callId"))
                                    .and_then(|v| v.as_str())
                                    .unwrap_or("call_0");
                                let name = item
                                    .get("name")
                                    .or_else(|| item.get("toolName"))
                                    .and_then(|v| v.as_str())
                                    .unwrap_or("");
                                let args_val = item
                                    .get("arguments")
                                    .or_else(|| item.get("input"))
                                    .cloned()
                                    .unwrap_or_else(|| json!({}));
                                let args_str = match args_val {
                                    Value::String(s) => s,
                                    other => serde_json::to_string(&other).unwrap_or_else(|_| "{}".into()),
                                };
                                if !name.is_empty() {
                                    tool_calls.push(json!({
                                        "id": id,
                                        "type": "function",
                                        "function": { "name": name, "arguments": args_str }
                                    }));
                                }
                            }
                        }
                    }
                }

                if text.is_empty() && tool_calls.is_empty() {
                    continue;
                }
                if tool_calls.is_empty() {
                    history.push(json!({ "role": "assistant", "content": text }));
                } else {
                    if text.is_empty() {
                        text = String::new();
                    }
                    history.push(json!({
                        "role": "assistant",
                        "content": text,
                        "tool_calls": tool_calls
                    }));
                }
            }
            "tool/result" => {
                let Some(msg) = ev.get("data").and_then(|d| d.get("message")) else {
                    continue;
                };
                let tid = msg
                    .get("toolCallId")
                    .or_else(|| msg.get("tool_call_id"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("call_0");
                let text = msg.get("content").map(text_of_value).unwrap_or_default();
                history.push(json!({
                    "role": "tool",
                    "tool_call_id": tid,
                    "content": text
                }));
            }
            _ => {}
        }
    }

    (history, completed_turns, total_in, total_out, max_seq.max(4))
}

fn create_subagent_session_file(
    id: &str,
    cwd: &str,
    provider: &str,
    model: &str,
    mode_preset: &str,
    approval_policy: &str,
    parent_session: &str,
    depth: usize,
) -> Result<PathBuf, String> {
    let dir = sessions_root().join(project_key(cwd)).join(id);
    fs::create_dir_all(&dir).map_err(|e| format!("mkdir {}: {e}", dir.display()))?;
    let file = dir.join("session.v4.jsonl.zstd");
    let ts = now_ms();
    let header = json!({
        "type": "session",
        "version": 4,
        "id": id,
        "createdAt": ts,
        "cwd": cwd,
        "origin": "subagent",
        "parentSession": parent_session,
        "delegationDepth": depth
    });
    let mut frame0_line = serde_json::to_string(&header).map_err(|e| e.to_string())?;
    frame0_line.push('\n');
    let frame0 = zstd::stream::encode_all(Cursor::new(frame0_line.as_bytes()), 3)
        .map_err(|e| format!("zstd encode subagent header failed: {e}"))?;

    let init_events = [
        json!({ "type": "permission/preset", "seq": 0, "time": ts, "data": { "preset": mode_preset } }),
        json!({ "type": "model/selection", "seq": 1, "time": ts, "data": { "provider": provider, "model": model } }),
        json!({ "type": "approval/policy", "seq": 2, "time": ts, "data": { "policy": approval_policy } }),
    ];
    let mut frame1_text = String::new();
    for ev in &init_events {
        let line = serde_json::to_string(ev).map_err(|e| e.to_string())?;
        frame1_text.push_str(&line);
        frame1_text.push('\n');
    }
    let frame1 = zstd::stream::encode_all(Cursor::new(frame1_text.as_bytes()), 3)
        .map_err(|e| format!("zstd encode subagent init failed: {e}"))?;

    let mut content = Vec::with_capacity(frame0.len() + frame1.len());
    content.extend_from_slice(&frame0);
    content.extend_from_slice(&frame1);
    crate::config::write_atomic(&file, &content, 0o600)?;
    let _ = ZSTD_MAGIC;
    Ok(file)
}

fn tool_allowed_in_ctx(ctx: &ToolContext, name: &str) -> bool {
    if ctx.disallowed_tools.contains(name) {
        return false;
    }
    if let Some(ref allow) = ctx.allowed_tools {
        return allow.contains(name);
    }
    true
}

fn summarize_tool_call(name: &str, args: &Value) -> String {
    match name {
        "read" | "write" | "edit" | "list_dir" => args
            .get("path")
            .or_else(|| args.get("file_path"))
            .and_then(|v| v.as_str())
            .unwrap_or(".")
            .to_string(),
        "glob" | "grep" => args
            .get("pattern")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        "bash" => args
            .get("command")
            .and_then(|v| v.as_str())
            .map(|s| s.chars().take(120).collect())
            .unwrap_or_default(),
        "run_code" => {
            let lines = args
                .get("code")
                .and_then(|v| v.as_str())
                .map(|s| s.lines().count())
                .unwrap_or(0);
            format!("{lines} lines")
        }
        "web_search" => args
            .get("query")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        "web_fetch" => args
            .get("url")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string(),
        _ if name == "subagent" || name.starts_with("subagent_") => args
            .get("task")
            .or_else(|| args.get("prompt"))
            .and_then(|v| v.as_str())
            .map(|s| s.chars().take(100).collect())
            .unwrap_or_default(),
        _ => serde_json::to_string(args)
            .unwrap_or_default()
            .chars()
            .take(100)
            .collect(),
    }
}

fn estimate_history_tokens(history: &[Value]) -> usize {
    let chars: usize = history
        .iter()
        .map(|v| serde_json::to_string(v).map(|s| s.len()).unwrap_or(0))
        .sum();
    chars.div_ceil(4)
}

fn is_declined_err(msg: &str) -> bool {
    let l = msg.to_ascii_lowercase();
    l.contains("declined") || l.contains("rejected") || l.contains("blocked by deny rule")
}

struct SubagentSlotGuard(Arc<AtomicUsize>);
impl Drop for SubagentSlotGuard {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::SeqCst);
    }
}

async fn run_subagent_call(
    cfg: &BsConfig,
    plan: &SubagentPlan,
    tool_name: &str,
    args: &Value,
    parent_ctx: &ToolContext,
    active_provider: &str,
    active_model: &str,
    depth: usize,
    parent_session_id: &str,
    active_subagents: Arc<AtomicUsize>,
) -> Result<String, String> {
    if depth >= MAX_DELEGATION_DEPTH {
        return Err(format!("subagent delegation depth limit ({MAX_DELEGATION_DEPTH}) reached"));
    }
    let prev = active_subagents.fetch_add(1, Ordering::SeqCst);
    let _guard = SubagentSlotGuard(active_subagents.clone());
    if !can_delegate(cfg, prev) {
        return Err("subagent concurrency limit reached".to_string());
    }

    let task = args
        .get("task")
        .or_else(|| args.get("prompt"))
        .and_then(|v| v.as_str())
        .map(str::trim)
        .filter(|s| !s.is_empty())
        .ok_or_else(|| format!("{tool_name} requires a non-empty task"))?
        .to_string();

    let route = crate::subagents::resolve_child_route(
        plan,
        tool_name,
        active_provider,
        active_model,
        &cfg.effort,
    )?;

    let mut child_cfg = cfg.clone();
    if let Some(p) = route.provider {
        child_cfg.provider = p;
    }
    if let Some(m) = route.model {
        child_cfg.model = m;
    }
    child_cfg.effort = route.reasoning_effort.unwrap_or_default();

    let allowed = parent_ctx
        .allowed_tools
        .as_ref()
        .map(|s| s.iter().cloned().collect());
    let disallowed: Vec<String> = parent_ctx.disallowed_tools.iter().cloned().collect();

    let mut child = Box::pin(AgentSession::start_inner(
        parent_ctx.cwd.clone(),
        child_cfg,
        None,
        allowed,
        disallowed,
        parent_ctx.approval_cb.clone(),
        depth + 1,
        Some(parent_session_id.to_string()),
        active_subagents,
    ))
    .await?;

    let res = Box::pin(child.send_turn(&task, &[], None)).await;
    child.shutdown().await;
    match res {
        Ok(out) => Ok(out.text),
        Err((_code, msg)) => Err(msg),
    }
}

impl AgentSession {
    pub async fn start(
        cwd: PathBuf,
        cfg: BsConfig,
        resume_id: Option<&str>,
        allowed_tools: Option<Vec<String>>,
        disallowed_tools: Vec<String>,
        approval_cb: Option<ApprovalCallback>,
    ) -> Result<AgentSession, String> {
        Self::start_inner(
            cwd,
            cfg,
            resume_id,
            allowed_tools,
            disallowed_tools,
            approval_cb,
            0,
            None,
            Arc::new(AtomicUsize::new(0)),
        )
        .await
    }

    #[allow(clippy::too_many_arguments)]
    async fn start_inner(
        cwd: PathBuf,
        cfg: BsConfig,
        resume_id: Option<&str>,
        allowed_tools: Option<Vec<String>>,
        disallowed_tools: Vec<String>,
        approval_cb: Option<ApprovalCallback>,
        delegation_depth: usize,
        parent_session: Option<String>,
        active_subagents: Arc<AtomicUsize>,
    ) -> Result<AgentSession, String> {
        ensure_home();
        let ttl = cfg.kv_cache_ttl;
        tokio::task::spawn_blocking(move || {
            let _ = sweep_kv_cache(ttl);
        });

        let mode = *get_mode(&cfg.mode);
        let mut tool_ctx = ToolContext::new(cwd.clone(), cfg.clone(), mode, approval_cb);
        tool_ctx.allowed_tools = allowed_tools.map(|v| v.into_iter().collect());
        tool_ctx.disallowed_tools = disallowed_tools.into_iter().collect();

        let (session_id, session_file, history, turns, total_prompt_tokens, total_completion_tokens, seq) =
            if let Some(rid) = resume_id.map(str::trim).filter(|s| !s.is_empty()) {
                let mut found = find_session(rid, Some(&cwd)).or_else(|| find_session(rid, None));
                if found.is_none()
                    && cfg
                        .peers
                        .as_ref()
                        .is_some_and(|p| p.values().any(|pc| pc.auto_sync == Some(true)))
                {
                    if pull_session_from_peers(Some(rid), Some(&cwd), &cfg).await {
                        found = find_session(rid, Some(&cwd)).or_else(|| find_session(rid, None));
                    }
                }
                let mut meta = found.ok_or_else(|| format!("session not found: {rid}"))?;
                if !meta.cwd.is_empty()
                    && Path::new(&meta.cwd) != cwd
                    && !Path::new(&meta.cwd).exists()
                {
                    if let Ok(reanchored) = reanchor_session_cwd(&meta, &cwd) {
                        meta = reanchored;
                    }
                }
                let parsed = read_events(&meta.file)?;
                let (hist, t_cnt, p_tok, c_tok, next_s) = reconstruct_history(&parsed.events);
                (meta.id, meta.file, hist, t_cnt, p_tok, c_tok, next_s)
            } else {
                let sid = Uuid::new_v4().to_string();
                let cwd_str = cwd.to_string_lossy();
                let policy = approval_policy_label(mode.permission);
                let file = if let Some(ref pid) = parent_session {
                    create_subagent_session_file(
                        &sid,
                        &cwd_str,
                        &cfg.provider,
                        &cfg.model,
                        mode.harness_preset.as_str(),
                        policy,
                        pid,
                        delegation_depth,
                    )?
                } else {
                    create_session_file(
                        &sid,
                        &cwd_str,
                        &cfg.provider,
                        &cfg.model,
                        mode.harness_preset.as_str(),
                        policy,
                    )?
                };
                (sid, file, Vec::new(), 0, 0, 0, 4)
            };

        let mut pending_notices = Vec::new();
        let mut mcp_clients_map: BTreeMap<String, Arc<Mutex<McpClient>>> = BTreeMap::new();
        let mut mcp_tools_map: BTreeMap<String, (String, String, McpToolDef)> = BTreeMap::new();

        let enabled_mcp: Vec<(String, _)> = cfg
            .mcp_servers
            .iter()
            .filter(|(_, m)| m.enabled != Some(false))
            .map(|(n, m)| (n.clone(), m.clone()))
            .collect();

        if !enabled_mcp.is_empty() {
            let futs = enabled_mcp.into_iter().map(|(name, mcfg)| async move {
                let fut = async {
                    let mut client = McpClient::connect(&mcfg).await?;
                    let _ = client.initialize().await?;
                    let tools = client.list_tools().await?;
                    Ok::<_, String>((client, tools))
                };
                let res = tokio::time::timeout(Duration::from_millis(MCP_CONNECT_TIMEOUT_MS), fut)
                    .await
                    .map_err(|_| format!("timed out after {MCP_CONNECT_TIMEOUT_MS}ms"))
                    .and_then(|r| r);
                (name, res)
            });

            for (name, res) in join_all(futs).await {
                match res {
                    Ok((client, tools)) => {
                        for t in tools {
                            let prefixed = format!("mcp__{name}__{}", t.name);
                            mcp_tools_map.insert(prefixed, (name.clone(), t.name.clone(), t));
                        }
                        mcp_clients_map.insert(name, Arc::new(Mutex::new(client)));
                    }
                    Err(e) => {
                        pending_notices.push((
                            format!("MCP server '{name}' failed to connect: {e}"),
                            "warn".to_string(),
                        ));
                    }
                }
            }
        }

        let mut tunnels = TunnelManager::default();
        let (route_url, peerd_fingerprint, peerd_bearer) =
            tunnels.resolve_route(&cfg.provider, &cfg).await?;
        let transport_label = transport_label_for(&cfg.provider, &cfg, &peerd_fingerprint);
        let init_provider = cfg.provider.clone();

        Ok(Self {
            session_id,
            session_file,
            cwd,
            cfg,
            mode,
            transport_label,
            history,
            last_stats: LiveStats::default(),
            total_prompt_tokens,
            total_completion_tokens,
            turns,
            tunnels,
            tool_ctx,
            ptc: None,
            mcp_clients: Arc::new(mcp_clients_map),
            mcp_tools: Arc::new(mcp_tools_map),
            active_route_provider: Some(init_provider),
            route_url,
            peerd_fingerprint,
            peerd_bearer,
            seq,
            delegation_depth,
            active_subagents,
            pending_notices,
        })
    }

    fn next_seq(&mut self) -> u64 {
        let s = self.seq;
        self.seq += 1;
        s
    }

    fn build_system_prompt(&self, ptc_enabled: bool, sub_plan: Option<&SubagentPlan>) -> String {
        let mut s = format!(
            "You are BS, a terminal coding agent running in the user's workspace ({}).\nPermission mode: {} ({}).\nUse tools to inspect files, search code, run commands, and make verified edits. Be concise, accurate, and cite file paths and outputs you directly observed.",
            self.cwd.display(),
            self.mode.id,
            self.mode.blurb
        );

        if self.mode.id == "plan" {
            s.push_str("\n\n");
            s.push_str(PLAN_GUIDANCE);
        }

        if !self.cfg.rules.trim().is_empty() {
            s.push_str("\n\n## User Rules\n");
            s.push_str(self.cfg.rules.trim());
        }

        let skills = list_skills(&self.cwd, self.cfg.agents_skills);
        if !skills.is_empty() {
            s.push_str("\n\n## Available Skills (load with the `skill` tool)\n");
            for sk in &skills {
                s.push_str(&format!("- {}: {}\n", sk.name, sk.description));
            }
        }

        if ptc_enabled {
            s.push_str(
                "\n\n## Programmatic Tool Calling (`run_code`)\nYou have `run_code` (async Python 3) where `await tools.<name>(args)` invokes any tool and `asyncio.gather(...)` runs calls concurrently.",
            );
        }

        if let Some(plan) = sub_plan {
            if !plan.solo && !plan.tools.is_empty() {
                s.push_str("\n\n## Subagents\n");
                for t in &plan.tools {
                    if tool_allowed_in_ctx(&self.tool_ctx, &t.tool_name) {
                        s.push_str(&format!("- {}: {}{}\n", t.tool_name, t.label, if t.note.is_empty() { String::new() } else { format!(" — {}", t.note) }));
                    }
                }
            }
        }

        s
    }

    fn assemble_tools(&self, ptc_enabled: bool, sub_plan: Option<&SubagentPlan>) -> Vec<Value> {
        let mut tools = builtin_tool_schemas(&self.tool_ctx);

        for (prefixed, (_srv, _orig, def)) in self.mcp_tools.iter() {
            if tool_allowed_in_ctx(&self.tool_ctx, prefixed) {
                tools.push(json!({
                    "type": "function",
                    "function": {
                        "name": prefixed,
                        "description": def.description,
                        "parameters": def.input_schema
                    }
                }));
            }
        }

        if ptc_enabled && tool_allowed_in_ctx(&self.tool_ctx, "run_code") {
            tools.push(json!({
                "type": "function",
                "function": {
                    "name": "run_code",
                    "description": "Execute async Python 3 code with `await tools.<tool_name>(args)` to batch or compose multiple tool calls in a single step.",
                    "parameters": {
                        "type": "object",
                        "properties": {
                            "code": { "type": "string", "description": "Python 3 code body" }
                        },
                        "required": ["code"]
                    }
                }
            }));
        }

        if let Some(plan) = sub_plan {
            if !plan.solo {
                for st in &plan.tools {
                    if tool_allowed_in_ctx(&self.tool_ctx, &st.tool_name) {
                        let desc = format!(
                            "Delegate a self-contained task to a subagent in the workspace.{}",
                            tool_note(st, plan)
                        );
                        tools.push(json!({
                            "type": "function",
                            "function": {
                                "name": st.tool_name,
                                "description": desc,
                                "parameters": {
                                    "type": "object",
                                    "properties": {
                                        "task": { "type": "string", "description": "Self-contained instructions for the subagent" },
                                        "prompt": { "type": "string", "description": "Alias for task" }
                                    },
                                    "required": ["task"]
                                }
                            }
                        }));
                    }
                }
            }
        }

        tools
    }

    async fn resolve_provider_route(
        &mut self,
        provider: &str,
    ) -> Result<(String, Option<String>, Option<String>), String> {
        if self.active_route_provider.as_deref() == Some(provider) && !self.route_url.is_empty() {
            return Ok((
                self.route_url.clone(),
                self.peerd_fingerprint.clone(),
                self.peerd_bearer.clone(),
            ));
        }
        let (url, fp, bearer) = self.tunnels.resolve_route(provider, &self.cfg).await?;
        self.active_route_provider = Some(provider.to_string());
        self.route_url = url.clone();
        self.peerd_fingerprint = fp.clone();
        self.peerd_bearer = bearer.clone();
        if provider == self.cfg.provider {
            self.transport_label = transport_label_for(provider, &self.cfg, &self.peerd_fingerprint);
        }
        Ok((url, fp, bearer))
    }

    fn effective_effort(&self, provider: &str, model: &str) -> Option<String> {
        if self.cfg.effort.is_empty() {
            return None;
        }
        let spec = reasoning_for(provider, model, &self.cfg);
        if spec.kind != ReasoningKind::Levels {
            return None;
        }
        let resolved = resolve_level(&spec, &self.cfg.effort).ok()?;
        if resolved.is_empty() {
            return None;
        }
        if let Some(ref wire_map) = spec.wire {
            if let Some(mapped) = wire_map.get(&resolved) {
                return Some(mapped.clone());
            }
        }
        Some(resolved)
    }

    pub async fn send_turn(
        &mut self,
        text: &str,
        images: &[ImageAttachment],
        ev_tx: Option<mpsc::UnboundedSender<AgentEvent>>,
    ) -> Result<TurnOutcome, (LlmErrorCode, String)> {
        if self.active_route_provider.is_none() {
            self.active_route_provider = Some(self.cfg.provider.clone());
        }

        if let Some(ref tx) = ev_tx {
            let _ = tx.send(AgentEvent::SessionReady {
                session_id: self.session_id.clone(),
                transport: self.transport_label.clone(),
            });
            for (ntext, level) in self.pending_notices.drain(..) {
                let _ = tx.send(AgentEvent::Notice { text: ntext, level });
            }
        } else {
            self.pending_notices.clear();
        }

        let ptc_enabled = self.cfg.harness_mode != "standard" && python_available("python3");
        let sub_plan = if solo_agent(&self.cfg) {
            None
        } else {
            match subagent_plan(&self.cfg) {
                Ok(p) => Some(p),
                Err(e) => {
                    if let Some(ref tx) = ev_tx {
                        let _ = tx.send(AgentEvent::Notice {
                            text: format!("subagent setup disabled: {e}"),
                            level: "warn".to_string(),
                        });
                    }
                    None
                }
            }
        };

        let sys_prompt = self.build_system_prompt(ptc_enabled, sub_plan.as_ref());
        let sys_msg = json!({ "role": "system", "content": sys_prompt });
        if self
            .history
            .first()
            .and_then(|m| m.get("role"))
            .and_then(|r| r.as_str())
            == Some("system")
        {
            self.history[0] = sys_msg;
        } else {
            self.history.insert(0, sys_msg);
        }

        let tools = self.assemble_tools(ptc_enabled, sub_plan.as_ref());

        self.turns += 1;
        let turn_num = self.turns;
        let seq_turn = self.next_seq();
        let _ = append_event(
            &self.session_file,
            &json!({
                "type": "turn/start",
                "seq": seq_turn,
                "time": now_ms(),
                "data": { "turn": turn_num }
            }),
        );

        let mut dsh_user_content = vec![json!({ "type": "text", "text": text })];
        for img in images {
            dsh_user_content.push(json!({
                "type": "image",
                "mimeType": img.mime_type,
                "bytes": img.bytes
            }));
        }
        let seq_user = self.next_seq();
        let _ = append_event(
            &self.session_file,
            &json!({
                "type": "user/message",
                "seq": seq_user,
                "time": now_ms(),
                "data": {
                    "source": { "kind": "user" },
                    "content": dsh_user_content
                }
            }),
        );

        let user_msg = if images.is_empty() {
            json!({ "role": "user", "content": text })
        } else {
            let mut parts = vec![json!({ "type": "text", "text": text })];
            for img in images {
                parts.push(json!({
                    "type": "image_url",
                    "image_url": { "url": format!("data:{};base64,{}", img.mime_type, img.data_b64) }
                }));
            }
            json!({ "role": "user", "content": parts })
        };
        self.history.push(user_msg);

        let mut active_provider = self.cfg.provider.clone();
        let mut active_model = self.cfg.model.clone();
        let has_or = get_key("openrouter", &self.cfg).is_some();
        let fb_chain = fallback_chain(&self.cfg, has_or);
        let mut fb_idx = 0usize;
        let mut tried_targets: BTreeSet<String> =
            BTreeSet::from([format!("{active_provider}:{active_model}")]);

        let max_steps = self.cfg.max_steps;
        let max_repeats = self.cfg.max_repeat_tool_calls;
        let max_auto_continue = self.cfg.auto_continue.unwrap_or(5);

        let mut steps = 0usize;
        let mut auto_continues = 0usize;
        let mut repeat_count = 0usize;
        let mut last_call_key = String::new();
        let mut any_tool_ran = false;
        let mut declined = false;
        let mut acc_text = String::new();
        let mut acc_thinking = String::new();
        let mut turn_prompt_tokens = 0u64;
        let mut turn_completion_tokens = 0u64;
        let mut final_finish_reason: String;

        loop {
            let (base_url, peerd_fp, peerd_bearer) = match self.resolve_provider_route(&active_provider).await {
                Ok(r) => r,
                Err(e) => {
                    if !any_tool_ran {
                        if let Some((next_p, next_m)) = Self::pick_next_fallback(
                            &self.cfg,
                            &fb_chain,
                            &mut fb_idx,
                            &mut tried_targets,
                            &active_provider,
                        ) {
                            if let Some(ref tx) = ev_tx {
                                let _ = tx.send(AgentEvent::Notice {
                                    text: format!("{active_model} route failed ({e}); falling back to {next_p}:{next_m}"),
                                    level: "warn".to_string(),
                                });
                            }
                            active_provider = next_p;
                            active_model = next_m;
                            continue;
                        }
                    }
                    self.record_turn_end(turn_num, "error", Some(&e));
                    return Err((LlmErrorCode::ProviderError, e));
                }
            };

            let wire_m = wire_model(&active_provider, &active_model, &self.cfg.model_variant);
            let pc = self.cfg.providers.get(&active_provider);
            let api_kind = pc
                .and_then(|p| p.api.as_deref())
                .or_else(|| preset(&active_provider).map(|pr| pr.api));
            let extra_headers = pc.and_then(|p| p.headers.as_ref());
            let api_key = peerd_bearer
                .clone()
                .or_else(|| get_key(&active_provider, &self.cfg));
            let effort = self.effective_effort(&active_provider, &active_model);
            let max_tok = max_tokens_for(&active_provider, &active_model, &self.cfg);

            let (tx_delta, mut rx_delta) = mpsc::unbounded_channel::<StreamDelta>();
            let ev_tx_fwd = ev_tx.clone();
            let fwd_handle = tokio::spawn(async move {
                while let Some(delta) = rx_delta.recv().await {
                    let Some(ref tx) = ev_tx_fwd else { continue };
                    match delta {
                        StreamDelta::Thinking(s) => {
                            let _ = tx.send(AgentEvent::ThinkingDelta(s));
                        }
                        StreamDelta::Text(s) => {
                            let _ = tx.send(AgentEvent::TextDelta(s));
                        }
                        StreamDelta::Stats(st) => {
                            let _ = tx.send(AgentEvent::Stats(st));
                        }
                    }
                }
            });

            let chat_req = ChatRequest {
                base_url: &base_url,
                api_kind,
                api_key: api_key.as_deref(),
                model: &wire_m,
                messages: self.history.clone(),
                tools: tools.clone(),
                reasoning_effort: effort.as_deref(),
                max_tokens: Some(max_tok),
                extra_headers,
                peerd_fingerprint: peerd_fp.as_deref(),
                timeout_ms: LLM_TIMEOUT_MS,
            };

            let chat_res = stream_chat(chat_req, Some(tx_delta)).await;
            let _ = fwd_handle.await;

            let resp = match chat_res {
                Ok(r) => r,
                Err(err) => {
                    if !any_tool_ran && err.code.is_fallback_eligible() {
                        if let Some((next_p, next_m)) = Self::pick_next_fallback(
                            &self.cfg,
                            &fb_chain,
                            &mut fb_idx,
                            &mut tried_targets,
                            &active_provider,
                        ) {
                            if let Some(ref tx) = ev_tx {
                                let _ = tx.send(AgentEvent::Notice {
                                    text: format!(
                                        "{active_model} unavailable ({}); falling back to {next_p}:{next_m}",
                                        err.message
                                    ),
                                    level: "warn".to_string(),
                                });
                            }
                            active_provider = next_p;
                            active_model = next_m;
                            continue;
                        }
                    }
                    self.record_turn_end(turn_num, "error", Some(&err.message));
                    return Err((err.code, err.message));
                }
            };

            self.last_stats = resp.stats.clone();
            let pt = resp.stats.prompt_tokens.unwrap_or(0);
            let ct = resp.stats.completion_tokens.unwrap_or(0);
            turn_prompt_tokens += pt;
            turn_completion_tokens += ct;
            self.total_prompt_tokens += pt;
            self.total_completion_tokens += ct;

            acc_text.push_str(&resp.text);
            acc_thinking.push_str(&resp.thinking);
            final_finish_reason = resp.finish_reason.clone();

            if resp.tool_calls.is_empty() {
                self.history.push(json!({
                    "role": "assistant",
                    "content": resp.text
                }));
                let seq_a = self.next_seq();
                let _ = append_event(
                    &self.session_file,
                    &json!({
                        "type": "assistant/message",
                        "seq": seq_a,
                        "time": now_ms(),
                        "data": {
                            "turn": turn_num,
                            "usage": { "inputTokens": pt, "outputTokens": ct, "totalTokens": pt + ct },
                            "message": {
                                "role": "assistant",
                                "source": { "provider": active_provider, "model": wire_m },
                                "content": [{ "type": "text", "text": resp.text }]
                            }
                        }
                    }),
                );

                if resp.finish_reason == "length" && auto_continues < max_auto_continue {
                    auto_continues += 1;
                    if let Some(ref tx) = ev_tx {
                        let _ = tx.send(AgentEvent::Notice {
                            text: format!(
                                "output cutoff — auto-continuing ({auto_continues}/{max_auto_continue})"
                            ),
                            level: "info".to_string(),
                        });
                    }
                    self.history.push(json!({
                        "role": "user",
                        "content": "Continue directly from where you stopped without repeating earlier text."
                    }));
                    continue;
                }
                break;
            }

            let tc_json: Vec<Value> = resp
                .tool_calls
                .iter()
                .map(|tc| {
                    json!({
                        "id": tc.id,
                        "type": "function",
                        "function": { "name": tc.name, "arguments": tc.arguments }
                    })
                })
                .collect();

            self.history.push(json!({
                "role": "assistant",
                "content": resp.text,
                "tool_calls": tc_json
            }));

            let mut dsh_content = Vec::new();
            if !resp.text.is_empty() {
                dsh_content.push(json!({ "type": "text", "text": resp.text }));
            }
            for tc in &resp.tool_calls {
                let parsed_args = serde_json::from_str::<Value>(&tc.arguments)
                    .unwrap_or_else(|_| Value::String(tc.arguments.clone()));
                dsh_content.push(json!({
                    "type": "toolCall",
                    "id": tc.id,
                    "name": tc.name,
                    "arguments": parsed_args
                }));
            }
            let seq_a = self.next_seq();
            let _ = append_event(
                &self.session_file,
                &json!({
                    "type": "assistant/message",
                    "seq": seq_a,
                    "time": now_ms(),
                    "data": {
                        "turn": turn_num,
                        "usage": { "inputTokens": pt, "outputTokens": ct, "totalTokens": pt + ct },
                        "message": {
                            "role": "assistant",
                            "source": { "provider": active_provider, "model": wire_m },
                            "content": dsh_content
                        }
                    }
                }),
            );

            let mut step_limit_hit = false;
            for (tc_idx, tc) in resp.tool_calls.iter().enumerate() {
                steps += 1;
                if max_steps > 0 && steps > max_steps {
                    step_limit_hit = true;
                    if let Some(ref tx) = ev_tx {
                        let _ = tx.send(AgentEvent::Notice {
                            text: format!("max_steps ({max_steps}) reached; stopping tool loop"),
                            level: "warn".to_string(),
                        });
                    }
                    for rem in &resp.tool_calls[tc_idx..] {
                        let msg = "error: max_steps limit reached".to_string();
                        self.history.push(json!({
                            "role": "tool",
                            "tool_call_id": rem.id,
                            "content": msg
                        }));
                        self.record_tool_result(turn_num, &rem.id, &rem.name, true, &msg);
                    }
                    final_finish_reason = "max_steps".to_string();
                    break;
                }

                let call_key = format!("{}:{}", tc.name, tc.arguments);
                if call_key == last_call_key {
                    repeat_count += 1;
                } else {
                    last_call_key = call_key;
                    repeat_count = 1;
                }
                if max_repeats > 0 && repeat_count > max_repeats {
                    let msg = format!(
                        "loop break: tool '{}' called identically {} times",
                        tc.name, repeat_count
                    );
                    if let Some(ref tx) = ev_tx {
                        let _ = tx.send(AgentEvent::Notice {
                            text: msg.clone(),
                            level: "warn".to_string(),
                        });
                    }
                    for rem in &resp.tool_calls[tc_idx..] {
                        self.history.push(json!({
                            "role": "tool",
                            "tool_call_id": rem.id,
                            "content": msg
                        }));
                        self.record_tool_result(turn_num, &rem.id, &rem.name, true, &msg);
                    }
                    self.record_turn_end(turn_num, "error", Some(&msg));
                    return Err((LlmErrorCode::LoopBreak, msg));
                }

                let args: Value = if tc.arguments.trim().is_empty() {
                    json!({})
                } else {
                    serde_json::from_str(&tc.arguments)
                        .unwrap_or_else(|_| json!({ "raw": tc.arguments }))
                };

                if let Some(ref tx) = ev_tx {
                    let _ = tx.send(AgentEvent::ToolStart {
                        id: tc.id.clone(),
                        name: tc.name.clone(),
                        summary: summarize_tool_call(&tc.name, &args),
                    });
                }

                any_tool_ran = true;
                let exec_res = self
                    .execute_single_tool(
                        &tc.name,
                        &args,
                        ptc_enabled,
                        sub_plan.as_ref(),
                        &active_provider,
                        &active_model,
                    )
                    .await;

                let (ok, output_str) = match exec_res {
                    Ok(s) => (true, s),
                    Err(e) => {
                        if is_declined_err(&e) {
                            declined = true;
                        }
                        (false, format!("Error: {e}"))
                    }
                };

                if let Some(ref tx) = ev_tx {
                    let _ = tx.send(AgentEvent::ToolEnd {
                        id: tc.id.clone(),
                        name: tc.name.clone(),
                        ok,
                        output: output_str.clone(),
                    });
                }

                self.history.push(json!({
                    "role": "tool",
                    "tool_call_id": tc.id,
                    "content": output_str
                }));
                self.record_tool_result(turn_num, &tc.id, &tc.name, !ok, &output_str);
            }

            if step_limit_hit {
                break;
            }

            if self.should_compact(&active_provider, &active_model, pt) {
                if let Ok((before_tokens, after_tokens)) = self.compact().await {
                    if let Some(ref tx) = ev_tx {
                        let _ = tx.send(AgentEvent::Compacted {
                            before_tokens,
                            after_tokens,
                        });
                    }
                }
            }
        }

        self.record_turn_end(turn_num, "completed", None);

        if let Some(ref tx) = ev_tx {
            let _ = tx.send(AgentEvent::TurnDone {
                finish_reason: final_finish_reason.clone(),
                prompt_tokens: turn_prompt_tokens,
                completion_tokens: turn_completion_tokens,
            });
        }

        if self
            .cfg
            .peers
            .as_ref()
            .is_some_and(|p| p.values().any(|pc| pc.auto_sync == Some(true)))
        {
            let sid = self.session_id.clone();
            let cfg_clone = self.cfg.clone();
            tokio::spawn(async move {
                sync_single_session_to_peers(&sid, &cfg_clone).await;
            });
        }

        let transport = transport_label_for(&active_provider, &self.cfg, &self.peerd_fingerprint);
        Ok(TurnOutcome {
            session_id: self.session_id.clone(),
            text: acc_text,
            thinking: acc_thinking,
            finish_reason: final_finish_reason,
            provider_used: active_provider,
            model_used: active_model,
            transport,
            prompt_tokens: turn_prompt_tokens,
            completion_tokens: turn_completion_tokens,
            steps,
            declined,
        })
    }

    fn pick_next_fallback(
        cfg: &BsConfig,
        chain: &[crate::models::ModelTarget],
        fb_idx: &mut usize,
        tried: &mut BTreeSet<String>,
        current_provider: &str,
    ) -> Option<(String, String)> {
        while *fb_idx < chain.len() {
            let cand = &chain[*fb_idx];
            *fb_idx += 1;
            let key = format!("{}:{}", cand.provider, cand.model);
            if tried.contains(&key) {
                continue;
            }
            if cand.provider != current_provider
                && provider_needs_key(&cand.provider, cfg)
                && get_key(&cand.provider, cfg).is_none()
            {
                continue;
            }
            tried.insert(key);
            return Some((cand.provider.clone(), cand.model.clone()));
        }
        None
    }

    fn should_compact(&self, provider: &str, model: &str, last_prompt_tokens: u64) -> bool {
        let thr = self.cfg.compact_threshold;
        if thr == 0 {
            return false;
        }
        let est = if last_prompt_tokens > 0 {
            last_prompt_tokens as usize
        } else {
            estimate_history_tokens(&self.history)
        };
        if thr <= 100 {
            let cw = context_window_for(provider, model, &self.cfg);
            est >= cw.saturating_mul(thr) / 100
        } else {
            est >= thr
        }
    }

    fn record_tool_result(
        &mut self,
        turn_num: usize,
        call_id: &str,
        tool_name: &str,
        is_error: bool,
        output: &str,
    ) {
        let seq = self.next_seq();
        let _ = append_event(
            &self.session_file,
            &json!({
                "type": "tool/result",
                "seq": seq,
                "time": now_ms(),
                "data": {
                    "turn": turn_num,
                    "message": {
                        "role": "tool",
                        "toolCallId": call_id,
                        "toolName": tool_name,
                        "isError": is_error,
                        "content": [{ "type": "text", "text": output }]
                    }
                }
            }),
        );
    }

    fn record_turn_end(&mut self, turn_num: usize, kind: &str, message: Option<&str>) {
        let seq = self.next_seq();
        let reason = match message {
            Some(m) => json!({ "kind": kind, "message": m }),
            None => json!({ "kind": kind }),
        };
        let _ = append_event(
            &self.session_file,
            &json!({
                "type": "turn/end",
                "seq": seq,
                "time": now_ms(),
                "data": { "turn": turn_num, "reason": reason }
            }),
        );
    }

    async fn execute_single_tool(
        &mut self,
        name: &str,
        args: &Value,
        ptc_enabled: bool,
        sub_plan: Option<&SubagentPlan>,
        active_provider: &str,
        active_model: &str,
    ) -> Result<String, String> {
        if name == "run_code" {
            if !ptc_enabled || !tool_allowed_in_ctx(&self.tool_ctx, "run_code") {
                return Err("run_code is disabled".to_string());
            }
            let code = args
                .get("code")
                .and_then(|v| v.as_str())
                .ok_or("run_code requires code")?;
            let mut ptc = self.ptc.take().unwrap_or_else(|| {
                PtcRunner::new(PtcConfig {
                    python_bin: "python3".to_string(),
                    cwd: Some(self.cwd.clone()),
                    ..Default::default()
                })
            });

            let ctx = self.tool_ctx.clone();
            let mcp_clients = self.mcp_clients.clone();
            let mcp_tools = self.mcp_tools.clone();
            let cfg_snap = self.cfg.clone();
            let plan_snap = sub_plan.cloned();
            let ap = active_provider.to_string();
            let am = active_model.to_string();
            let depth = self.delegation_depth;
            let sid = self.session_id.clone();
            let active_subs = self.active_subagents.clone();

            let res = ptc
                .run_code(code, move |tname, targs| {
                    let ctx = ctx.clone();
                    let mcp_clients = mcp_clients.clone();
                    let mcp_tools = mcp_tools.clone();
                    let cfg_snap = cfg_snap.clone();
                    let plan_snap = plan_snap.clone();
                    let ap = ap.clone();
                    let am = am.clone();
                    let sid = sid.clone();
                    let active_subs = active_subs.clone();
                    async move {
                        if tname == "run_code" {
                            return Err("nested run_code is not allowed".to_string());
                        }
                        if let Some((srv, orig, _)) = mcp_tools.get(&tname) {
                            if !tool_allowed_in_ctx(&ctx, &tname) {
                                return Err(format!("tool {tname} is disallowed"));
                            }
                            let client = mcp_clients
                                .get(srv)
                                .ok_or_else(|| format!("MCP server {srv} not connected"))?;
                            let r = client.lock().await.call_tool(orig, targs).await?;
                            return if r.is_error {
                                Err(r.text)
                            } else {
                                Ok(Value::String(r.text))
                            };
                        }
                        if tname == "subagent" || tname.starts_with("subagent_") {
                            if !tool_allowed_in_ctx(&ctx, &tname) {
                                return Err(format!("tool {tname} is disallowed"));
                            }
                            let plan = plan_snap
                                .as_ref()
                                .ok_or_else(|| "subagents are disabled".to_string())?;
                            let out = run_subagent_call(
                                &cfg_snap,
                                plan,
                                &tname,
                                &targs,
                                &ctx,
                                &ap,
                                &am,
                                depth,
                                &sid,
                                active_subs,
                            )
                            .await?;
                            return Ok(Value::String(out));
                        }
                        let out = run_builtin_tool(&ctx, &tname, &targs).await?;
                        Ok(Value::String(out))
                    }
                })
                .await;
            self.ptc = Some(ptc);
            return res.map(|r| format_run_result(&r));
        }

        if let Some((srv, orig, _)) = self.mcp_tools.get(name).cloned() {
            if !tool_allowed_in_ctx(&self.tool_ctx, name) {
                return Err(format!("tool {name} is disallowed"));
            }
            let client = self
                .mcp_clients
                .get(&srv)
                .ok_or_else(|| format!("MCP server {srv} not connected"))?
                .clone();
            let res = client.lock().await.call_tool(&orig, args.clone()).await?;
            return if res.is_error {
                Err(res.text)
            } else {
                Ok(res.text)
            };
        }

        if name == "subagent" || name.starts_with("subagent_") {
            if !tool_allowed_in_ctx(&self.tool_ctx, name) {
                return Err(format!("tool {name} is disallowed"));
            }
            let plan = sub_plan.ok_or_else(|| "subagents are disabled".to_string())?;
            return run_subagent_call(
                &self.cfg,
                plan,
                name,
                args,
                &self.tool_ctx,
                active_provider,
                active_model,
                self.delegation_depth,
                &self.session_id,
                self.active_subagents.clone(),
            )
            .await;
        }

        run_builtin_tool(&self.tool_ctx, name, args).await
    }

    pub async fn compact(&mut self) -> Result<(usize, usize), String> {
        let before_tokens = estimate_history_tokens(&self.history);
        let has_sys = self
            .history
            .first()
            .and_then(|m| m.get("role"))
            .and_then(|r| r.as_str())
            == Some("system");
        let start_idx = usize::from(has_sys);
        if self.history.len().saturating_sub(start_idx) <= 6 {
            return Ok((before_tokens, before_tokens));
        }

        let mut split_at = self.history.len() - 6;
        while split_at < self.history.len()
            && self.history[split_at]
                .get("role")
                .and_then(|r| r.as_str())
                == Some("tool")
        {
            split_at += 1;
        }
        if split_at <= start_idx || split_at >= self.history.len() {
            return Ok((before_tokens, before_tokens));
        }

        let older = self.history[start_idx..split_at].to_vec();
        let recent = self.history[split_at..].to_vec();

        let summary = match self.summarize_messages_via_llm(&older).await {
            Ok(s) if !s.trim().is_empty() => s.trim().to_string(),
            _ => fallback_summarize_messages(&older),
        };

        let mut next_history = Vec::with_capacity(recent.len() + 2);
        if has_sys {
            next_history.push(self.history[0].clone());
        }
        next_history.push(json!({
            "role": "user",
            "content": format!("[Compacted conversation summary]\n{summary}")
        }));
        next_history.extend(recent);

        self.history = next_history;
        let after_tokens = estimate_history_tokens(&self.history);

        let seq = self.next_seq();
        let _ = append_event(
            &self.session_file,
            &json!({
                "type": "session/compact",
                "seq": seq,
                "time": now_ms(),
                "data": {
                    "beforeTokens": before_tokens,
                    "afterTokens": after_tokens,
                    "summary": summary
                }
            }),
        );

        Ok((before_tokens, after_tokens))
    }

    async fn summarize_messages_via_llm(&mut self, older: &[Value]) -> Result<String, String> {
        let provider = self.cfg.provider.clone();
        let model = self.cfg.model.clone();
        let (base_url, peerd_fp, peerd_bearer) = self.resolve_provider_route(&provider).await?;
        let wire_m = wire_model(&provider, &model, &self.cfg.model_variant);
        let pc = self.cfg.providers.get(&provider);
        let api_kind = pc
            .and_then(|p| p.api.as_deref())
            .or_else(|| preset(&provider).map(|pr| pr.api));
        let extra_headers = pc.and_then(|p| p.headers.as_ref());
        let api_key = peerd_bearer.or_else(|| get_key(&provider, &self.cfg));

        let mut transcript = String::new();
        for m in older {
            let role = m.get("role").and_then(|r| r.as_str()).unwrap_or("unknown");
            let content = m.get("content").map(text_of_value).unwrap_or_default();
            if !content.is_empty() {
                let clipped: String = content.chars().take(600).collect();
                transcript.push_str(&format!("[{role}] {clipped}\n"));
            }
            if transcript.len() > 24_000 {
                break;
            }
        }

        let msgs = vec![
            json!({
                "role": "system",
                "content": "Summarize the following conversation turns concisely. Preserve file paths, decisions, errors, and open tasks."
            }),
            json!({
                "role": "user",
                "content": transcript
            }),
        ];

        let req = ChatRequest {
            base_url: &base_url,
            api_kind,
            api_key: api_key.as_deref(),
            model: &wire_m,
            messages: msgs,
            tools: Vec::new(),
            reasoning_effort: None,
            max_tokens: Some(1024),
            extra_headers,
            peerd_fingerprint: peerd_fp.as_deref(),
            timeout_ms: 20_000,
        };
        let resp = stream_chat(req, None).await.map_err(|e| e.message)?;
        Ok(resp.text)
    }

    pub fn set_mode(&mut self, mode: ModeDef) {
        self.mode = mode;
        self.cfg.mode = mode.id.to_string();
        self.tool_ctx.mode = mode;
        self.tool_ctx.cfg.mode = mode.id.to_string();
    }

    pub fn set_model(&mut self, provider: &str, model: &str) {
        self.cfg.provider = provider.to_string();
        self.cfg.model = model.to_string();
        self.tool_ctx.cfg.provider = provider.to_string();
        self.tool_ctx.cfg.model = model.to_string();
        self.active_route_provider = None;
    }

    pub fn set_effort(&mut self, effort: &str) {
        let norm = resolve_effort(effort);
        self.cfg.effort = norm.clone();
        self.tool_ctx.cfg.effort = norm;
    }

    pub fn set_tool_network(&mut self, allow: bool) {
        self.cfg.tool_network = allow;
        self.tool_ctx.tool_network = allow;
        self.tool_ctx.cfg.tool_network = allow;
    }

    pub async fn shutdown(&mut self) {
        if let Some(mut ptc) = self.ptc.take() {
            ptc.shutdown().await;
        }
        for (_name, client) in self.mcp_clients.iter() {
            client.lock().await.close().await;
        }
        self.tunnels.close_all();
    }
}

fn fallback_summarize_messages(older: &[Value]) -> String {
    let mut lines = Vec::new();
    for m in older {
        let role = m.get("role").and_then(|r| r.as_str()).unwrap_or("msg");
        let text = m.get("content").map(text_of_value).unwrap_or_default();
        let trimmed = text.trim();
        if !trimmed.is_empty() {
            let clip: String = trimmed.chars().take(160).collect();
            lines.push(format!("- {role}: {clip}"));
        }
        if lines.len() >= 12 {
            break;
        }
    }
    if lines.is_empty() {
        "Earlier conversation turns compacted.".to_string()
    } else {
        lines.join("\n")
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::config::ProviderConfig;
    use crate::sessions::read_events;
    use bytes::Bytes;
    use http_body_util::{BodyExt, Full};
    use hyper::server::conn::http1;
    use hyper::service::service_fn;
    use hyper::{Request, Response, StatusCode};
    use hyper_util::rt::TokioIo;
    use std::convert::Infallible;
    use std::env;
    use std::sync::atomic::AtomicUsize;
    use tokio::net::TcpListener;

    struct EnvGuard {
        prev_home: Option<String>,
        prev_store: Option<String>,
    }

    impl EnvGuard {
        fn new(bs_home: &Path, store: &Path) -> Self {
            let prev_home = env::var("BS_HOME").ok();
            let prev_store = env::var("BS_SESSION_STORE").ok();
            unsafe {
                env::set_var("BS_HOME", bs_home);
                env::set_var("BS_SESSION_STORE", store);
            }
            Self {
                prev_home,
                prev_store,
            }
        }
    }

    impl Drop for EnvGuard {
        fn drop(&mut self) {
            unsafe {
                match &self.prev_home {
                    Some(v) => env::set_var("BS_HOME", v),
                    None => env::remove_var("BS_HOME"),
                }
                match &self.prev_store {
                    Some(v) => env::set_var("BS_SESSION_STORE", v),
                    None => env::remove_var("BS_SESSION_STORE"),
                }
            }
        }
    }

    fn mk_temp_dir(label: &str) -> PathBuf {
        let dir = env::temp_dir().join(format!(
            "bscode-agent-test-{label}-{}-{}",
            std::process::id(),
            now_ms()
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    async fn spawn_mock_sse_server<F, Fut>(handler: F) -> (String, tokio::task::JoinHandle<()>)
    where
        F: Fn(usize, Value) -> Fut + Send + Sync + 'static,
        Fut: std::future::Future<Output = (StatusCode, String, String)> + Send,
    {
        let listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let addr = listener.local_addr().unwrap();
        let count = Arc::new(AtomicUsize::new(0));
        let handler = Arc::new(handler);

        let handle = tokio::spawn(async move {
            loop {
                let Ok((stream, _)) = listener.accept().await else {
                    break;
                };
                let io = TokioIo::new(stream);
                let count = count.clone();
                let handler = handler.clone();
                tokio::spawn(async move {
                    let svc = service_fn(move |req: Request<hyper::body::Incoming>| {
                        let count = count.clone();
                        let handler = handler.clone();
                        async move {
                            let idx = count.fetch_add(1, Ordering::SeqCst);
                            let body_bytes = req
                                .into_body()
                                .collect()
                                .await
                                .map(|b| b.to_bytes())
                                .unwrap_or_default();
                            let body_json: Value =
                                serde_json::from_slice(&body_bytes).unwrap_or(Value::Null);
                            let (status, ctype, resp_body) = handler(idx, body_json).await;
                            Ok::<_, Infallible>(
                                Response::builder()
                                    .status(status)
                                    .header("content-type", ctype)
                                    .body(Full::new(Bytes::from(resp_body)))
                                    .unwrap(),
                            )
                        }
                    });
                    let _ = http1::Builder::new().serve_connection(io, svc).await;
                });
            }
        });

        (format!("http://127.0.0.1:{}/v1", addr.port()), handle)
    }

    fn test_cfg(base_url: &str, mode: &str) -> BsConfig {
        let mut cfg = BsConfig::default();
        cfg.provider = "mock".to_string();
        cfg.model = "mock-model".to_string();
        cfg.mode = mode.to_string();
        cfg.harness_mode = "standard".to_string();
        cfg.max_agents = 1;
        cfg.providers.insert(
            "mock".to_string(),
            ProviderConfig {
                base_url: base_url.to_string(),
                models: vec!["mock-model".to_string()],
                no_key: Some(true),
                ..Default::default()
            },
        );
        cfg
    }

    #[test]
    fn image_attachment_magic_and_errors() {
        let tmp = mk_temp_dir("img");
        let png_path = tmp.join("sample.bin");
        let png_bytes = [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A, 0x00, 0x01];
        fs::write(&png_path, png_bytes).unwrap();

        let att = load_image_attachment(Path::new("sample.bin"), &tmp).unwrap();
        assert_eq!(att.mime_type, "image/png");
        assert_eq!(att.bytes, png_bytes.len());
        assert_eq!(
            att.data_b64,
            base64::engine::general_purpose::STANDARD.encode(png_bytes)
        );

        let webp_path = tmp.join("pic.dat");
        fs::write(&webp_path, b"RIFF\x00\x00\x00\x00WEBPdata").unwrap();
        assert_eq!(
            load_image_attachment(&webp_path, &tmp).unwrap().mime_type,
            "image/webp"
        );

        let jpg_path = tmp.join("ext.jpg");
        fs::write(&jpg_path, b"ext-fallback").unwrap();
        assert_eq!(
            load_image_attachment(&jpg_path, &tmp).unwrap().mime_type,
            "image/jpeg"
        );

        let bad_path = tmp.join("notes.txt");
        fs::write(&bad_path, b"plain text").unwrap();
        assert!(load_image_attachment(&bad_path, &tmp).is_err());
        assert!(load_image_attachment(Path::new("missing.png"), &tmp).is_err());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn sse_tool_call_list_dir_stats_and_dsh_persistence() {
        let _lock = crate::TEST_ENV_LOCK.lock().await;
        let tmp = mk_temp_dir("sse-tool");
        let bs_home = tmp.join("bs-home");
        let store = tmp.join("sessions");
        let work = tmp.join("workspace");
        fs::create_dir_all(&work).unwrap();
        fs::write(work.join("alpha.rs"), "fn main() {}\n").unwrap();
        fs::write(work.join("readme.md"), "# hello\n").unwrap();
        let _guard = EnvGuard::new(&bs_home, &store);

        let seen_tool_output = Arc::new(Mutex::new(String::new()));
        let seen_tool_output_srv = seen_tool_output.clone();

        let (base_url, srv_handle) = spawn_mock_sse_server(move |idx, req_json| {
            let seen_tool_output_srv = seen_tool_output_srv.clone();
            async move {
                if idx == 0 {
                    let sse = concat!(
                        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_ls_1\",\"type\":\"function\",\"function\":{\"name\":\"list_dir\",\"arguments\":\"{\\\"path\\\":\\\"\"}}]}}]}\n\n",
                        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\".\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}],\"stats\":{\"prompt_tokens\":40,\"reused_tokens\":10,\"decode_tokens\":8,\"decode_tok_s\":80.0,\"ttft_s\":0.025}}\n\n",
                        "data: [DONE]\n\n"
                    );
                    (StatusCode::OK, "text/event-stream".to_string(), sse.to_string())
                } else {
                    if let Some(msgs) = req_json.get("messages").and_then(|v| v.as_array()) {
                        for m in msgs {
                            if m.get("role").and_then(|v| v.as_str()) == Some("tool") {
                                if let Some(c) = m.get("content").and_then(|v| v.as_str()) {
                                    *seen_tool_output_srv.lock().await = c.to_string();
                                }
                            }
                        }
                    }
                    let sse = concat!(
                        "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"checking files \"}}]}\n\n",
                        "data: {\"choices\":[{\"delta\":{\"content\":\"Found alpha.rs \"}}]}\n\n",
                        "data: {\"choices\":[{\"delta\":{\"content\":\"and readme.md.\"},\"finish_reason\":\"stop\"}],\"stats\":{\"prompt_tokens\":80,\"reused_tokens\":60,\"decode_tokens\":12,\"decode_tok_s\":125.6,\"ttft_s\":0.032}}\n\n",
                        "data: [DONE]\n\n"
                    );
                    (StatusCode::OK, "text/event-stream".to_string(), sse.to_string())
                }
            }
        })
        .await;

        let cfg = test_cfg(&base_url, "auto");
        let mut session = AgentSession::start(work.clone(), cfg.clone(), None, None, vec![], None)
            .await
            .unwrap();
        assert_eq!(session.transport_label, "direct");

        let (ev_tx, mut ev_rx) = mpsc::unbounded_channel();
        let outcome = session
            .send_turn("List files in the workspace", &[], Some(ev_tx))
            .await
            .unwrap();

        assert_eq!(outcome.text, "Found alpha.rs and readme.md.");
        assert_eq!(outcome.thinking, "checking files ");
        assert_eq!(outcome.finish_reason, "stop");
        assert_eq!(outcome.steps, 1);
        assert!(!outcome.declined);
        assert_eq!(outcome.prompt_tokens, 120);
        assert_eq!(outcome.completion_tokens, 20);
        assert_eq!(session.last_stats.ttft_ms, Some(32.0));
        assert_eq!(session.last_stats.tok_per_sec, Some(125.6));
        assert_eq!(session.last_stats.cache_pct, Some(75));

        let tool_out = seen_tool_output.lock().await.clone();
        assert!(tool_out.contains("alpha.rs"), "got: {tool_out}");
        assert!(tool_out.contains("readme.md"), "got: {tool_out}");

        let mut events_seen = Vec::new();
        while let Ok(ev) = ev_rx.try_recv() {
            events_seen.push(ev);
        }
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::SessionReady { .. })));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::ToolStart { name, .. } if name == "list_dir")));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::ToolEnd { name, ok: true, .. } if name == "list_dir")));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::ThinkingDelta(_))));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::TextDelta(_))));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::Stats(_))));
        assert!(events_seen.iter().any(|e| matches!(e, AgentEvent::TurnDone { .. })));

        // Verify valid DSH v4 zstd events readable by sessions::read_events
        let parsed = read_events(&session.session_file).unwrap();
        assert_eq!(parsed.header["type"], "session");
        assert_eq!(parsed.header["version"], 4);
        assert_eq!(parsed.header["id"], session.session_id);
        assert!(parsed.events.iter().any(|e| e["type"] == "user/message"));
        assert!(parsed.events.iter().any(|e| e["type"] == "assistant/message"));
        assert!(parsed.events.iter().any(|e| e["type"] == "tool/result"));
        assert!(parsed.events.iter().any(|e| e["type"] == "turn/end"));

        let sid = session.session_id.clone();
        session.shutdown().await;

        // Verify resume reconstructs full conversation memory (user + tool_call + tool_result + assistant)
        let resumed = AgentSession::start(work.clone(), cfg, Some(&sid), None, vec![], None)
            .await
            .unwrap();
        assert_eq!(resumed.session_id, sid);
        assert_eq!(resumed.turns, 1);
        assert!(resumed.history.iter().any(|m| m["role"] == "user" && m["content"] == "List files in the workspace"));
        assert!(resumed.history.iter().any(|m| m["role"] == "tool" && m["tool_call_id"] == "call_ls_1"));
        assert!(resumed.history.iter().any(|m| m["role"] == "assistant" && m["content"] == "Found alpha.rs and readme.md."));

        srv_handle.abort();
        let _ = fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn auto_continue_fallback_compact_and_setters() {
        let _lock = crate::TEST_ENV_LOCK.lock().await;
        let tmp = mk_temp_dir("extras");
        let bs_home = tmp.join("bs-home");
        let store = tmp.join("sessions");
        let work = tmp.join("workspace");
        fs::create_dir_all(&work).unwrap();
        let _guard = EnvGuard::new(&bs_home, &store);

        let (base_url, srv_handle) = spawn_mock_sse_server(|idx, _req| async move {
            match idx {
                0 => {
                    // Trigger fallback via 503 ProviderError
                    (StatusCode::SERVICE_UNAVAILABLE, "text/plain".into(), "upstream busy".into())
                }
                1 => {
                    // Fallback succeeds, hits length cutoff
                    let sse = "data: {\"choices\":[{\"delta\":{\"content\":\"Part 1 \"},\"finish_reason\":\"length\"}]}\n\ndata: [DONE]\n\n";
                    (StatusCode::OK, "text/event-stream".into(), sse.into())
                }
                _ => {
                    // Auto-continue completes
                    let sse = "data: {\"choices\":[{\"delta\":{\"content\":\"Part 2.\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
                    (StatusCode::OK, "text/event-stream".into(), sse.into())
                }
            }
        })
        .await;

        let mut cfg = test_cfg(&base_url, "plan");
        cfg.fallback_models = Some(vec!["mock:fallback-model".to_string()]);
        let mut session = AgentSession::start(work.clone(), cfg, None, None, vec![], None)
            .await
            .unwrap();

        let out = session.send_turn("Write a two part answer", &[], None).await.unwrap();
        assert_eq!(out.text, "Part 1 Part 2.");
        assert_eq!(out.model_used, "fallback-model");

        // Test setters
        session.set_mode(*get_mode("auto"));
        assert_eq!(session.mode.id, "auto");
        session.set_model("mock", "other-model");
        assert_eq!(session.cfg.model, "other-model");
        session.set_effort("high");
        assert_eq!(session.cfg.effort, "high");
        session.set_tool_network(true);
        assert!(session.cfg.tool_network);

        // Test compact keeping system + summary + last 6 messages
        for i in 0..8 {
            session.history.push(json!({ "role": "user", "content": format!("msg {i}") }));
            session.history.push(json!({ "role": "assistant", "content": format!("reply {i}") }));
        }
        let (before, after) = session.compact().await.unwrap();
        assert!(before > after);
        assert_eq!(session.history[0]["role"], "system");
        assert!(session.history[1]["content"].as_str().unwrap().contains("Compacted conversation summary"));
        assert_eq!(session.history.len(), 8); // system + summary + 6 recent

        session.shutdown().await;
        srv_handle.abort();
        let _ = fs::remove_dir_all(&tmp);
    }

    #[tokio::test]
    async fn declined_plan_mode_loop_break_and_ptc_run_code() {
        let _lock = crate::TEST_ENV_LOCK.lock().await;
        let tmp = mk_temp_dir("declined-ptc");
        let bs_home = tmp.join("bs-home");
        let store = tmp.join("sessions");
        let work = tmp.join("workspace");
        fs::create_dir_all(&work).unwrap();
        fs::write(work.join("item.txt"), "hello").unwrap();
        let _guard = EnvGuard::new(&bs_home, &store);

        // 1. Declined edit in plan mode
        let (base_url, srv_handle) = spawn_mock_sse_server(|idx, _req| async move {
            if idx == 0 {
                let sse = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"write\",\"arguments\":\"{\\\"path\\\":\\\"x.txt\\\",\\\"content\\\":\\\"hi\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n";
                (StatusCode::OK, "text/event-stream".into(), sse.into())
            } else {
                let sse = "data: {\"choices\":[{\"delta\":{\"content\":\"Edit was declined.\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
                (StatusCode::OK, "text/event-stream".into(), sse.into())
            }
        })
        .await;

        let cfg = test_cfg(&base_url, "plan");
        let mut session = AgentSession::start(work.clone(), cfg, None, None, vec![], None)
            .await
            .unwrap();
        let out = session.send_turn("Try writing x.txt", &[], None).await.unwrap();
        assert!(out.declined);
        assert_eq!(out.text, "Edit was declined.");
        assert!(!work.join("x.txt").exists());
        session.shutdown().await;
        srv_handle.abort();

        // 2. Loop breaker on repeated identical tool calls
        let (base_url2, srv_handle2) = spawn_mock_sse_server(|_idx, _req| async move {
            let sse = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_rep\",\"type\":\"function\",\"function\":{\"name\":\"list_dir\",\"arguments\":\"{\\\"path\\\":\\\".\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n";
            (StatusCode::OK, "text/event-stream".into(), sse.into())
        })
        .await;
        let mut cfg2 = test_cfg(&base_url2, "auto");
        cfg2.max_repeat_tool_calls = 2;
        let mut s2 = AgentSession::start(work.clone(), cfg2, None, None, vec![], None)
            .await
            .unwrap();
        let err = s2.send_turn("Loop forever", &[], None).await.unwrap_err();
        assert_eq!(err.0, LlmErrorCode::LoopBreak);
        s2.shutdown().await;
        srv_handle2.abort();

        // 3. PTC run_code if python3 is available
        if python_available("python3") {
            let ptc_seen = Arc::new(Mutex::new(String::new()));
            let ptc_seen_srv = ptc_seen.clone();
            let (base_url3, srv_handle3) = spawn_mock_sse_server(move |idx, req| {
                let ptc_seen_srv = ptc_seen_srv.clone();
                async move {
                    if idx == 0 {
                        let sse = "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_ptc\",\"type\":\"function\",\"function\":{\"name\":\"run_code\",\"arguments\":\"{\\\"code\\\":\\\"return await tools.list_dir({'path': '.'})\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n";
                        (StatusCode::OK, "text/event-stream".into(), sse.into())
                    } else {
                        if let Some(msgs) = req.get("messages").and_then(|v| v.as_array()) {
                            for m in msgs {
                                if m.get("role").and_then(|v| v.as_str()) == Some("tool") {
                                    if let Some(c) = m.get("content").and_then(|v| v.as_str()) {
                                        *ptc_seen_srv.lock().await = c.to_string();
                                    }
                                }
                            }
                        }
                        let sse = "data: {\"choices\":[{\"delta\":{\"content\":\"PTC done.\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n";
                        (StatusCode::OK, "text/event-stream".into(), sse.into())
                    }
                }
            })
            .await;

            let mut cfg3 = test_cfg(&base_url3, "auto");
            cfg3.harness_mode = "ptc".to_string();
            let mut s3 = AgentSession::start(work.clone(), cfg3, None, None, vec![], None)
                .await
                .unwrap();
            let out3 = s3.send_turn("Run python tool", &[], None).await.unwrap();
            assert_eq!(out3.text, "PTC done.");
            assert!(ptc_seen.lock().await.contains("item.txt"));
            s3.shutdown().await;
            srv_handle3.abort();
        }

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn reconstruct_history_skips_failed_turns_and_handles_compact() {
        let events = vec![
            json!({ "type": "turn/start", "seq": 4, "data": { "turn": 1 } }),
            json!({ "type": "user/message", "seq": 5, "data": { "source": { "kind": "user" }, "content": "q1" } }),
            json!({ "type": "assistant/message", "seq": 6, "data": { "turn": 1, "message": { "content": [{ "type": "text", "text": "a1" }] } } }),
            json!({ "type": "turn/end", "seq": 7, "data": { "turn": 1, "reason": { "kind": "completed" } } }),
            json!({ "type": "turn/start", "seq": 8, "data": { "turn": 2 } }),
            json!({ "type": "user/message", "seq": 9, "data": { "source": { "kind": "user" }, "content": "q2-fail" } }),
            json!({ "type": "turn/end", "seq": 10, "data": { "turn": 2, "reason": { "kind": "error", "message": "boom" } } }),
        ];
        let (hist, turns, _, _, next_seq) = reconstruct_history(&events);
        assert_eq!(turns, 1);
        assert_eq!(next_seq, 11);
        assert_eq!(hist.len(), 2);
        assert_eq!(hist[0]["content"], "q1");
        assert_eq!(hist[1]["content"], "a1");
    }
}
