use crate::brand::{COMMAND, VERSION};
use crate::config::{load_config, save_config, settings_view, BsConfig, McpServerConfig};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::env;
use std::path::Path;
use std::process::Stdio;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::Duration;
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::process::{Child, ChildStdin, ChildStdout, Command};
use tokio::time::timeout;
use url::Url;

pub const MCP_PROTOCOL_VERSION: &str = "2025-06-18";
pub const DEFAULT_MCP_TIMEOUT_MS: u64 = 30_000;
pub const PROBE_TIMEOUT_MS: u64 = 8_000;

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct McpToolDef {
    pub name: String,
    #[serde(default)]
    pub description: String,
    #[serde(default = "default_schema")]
    pub input_schema: Value,
}

fn default_schema() -> Value {
    json!({ "type": "object", "properties": {} })
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct McpCallResult {
    #[serde(default)]
    pub content: Vec<Value>,
    #[serde(default)]
    pub is_error: bool,
    #[serde(default)]
    pub text: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct McpServerInfo {
    #[serde(default)]
    pub name: Option<String>,
    #[serde(default)]
    pub version: Option<String>,
    #[serde(default)]
    pub protocol_version: Option<String>,
    #[serde(default)]
    pub capabilities: Value,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub struct McpProbeResult {
    pub name: String,
    pub ok: bool,
    pub detail: String,
}

pub fn resolve_command(cmd: &str) -> String {
    if cmd.contains('/') {
        return cmd.to_string();
    }
    if let Ok(path_env) = env::var("PATH") {
        for dir in env::split_paths(&path_env) {
            let candidate = dir.join(cmd);
            if candidate.is_file() {
                return candidate.to_string_lossy().into_owned();
            }
        }
    }
    cmd.to_string()
}

fn initialize_params() -> Value {
    json!({
        "protocolVersion": MCP_PROTOCOL_VERSION,
        "capabilities": {},
        "clientInfo": {
            "name": COMMAND,
            "version": VERSION,
        }
    })
}

fn parse_server_info(result: &Value) -> McpServerInfo {
    let info = result.get("serverInfo");
    McpServerInfo {
        name: info
            .and_then(|s| s.get("name"))
            .and_then(|v| v.as_str())
            .map(str::to_string),
        version: info
            .and_then(|s| s.get("version"))
            .and_then(|v| v.as_str())
            .map(str::to_string),
        protocol_version: result
            .get("protocolVersion")
            .and_then(|v| v.as_str())
            .map(str::to_string),
        capabilities: result.get("capabilities").cloned().unwrap_or(Value::Null),
    }
}

fn parse_tools_page(result: &Value) -> (Vec<McpToolDef>, Option<String>) {
    let mut out = Vec::new();
    if let Some(arr) = result.get("tools").and_then(|v| v.as_array()) {
        for item in arr {
            if let Ok(def) = serde_json::from_value::<McpToolDef>(item.clone()) {
                out.push(def);
            }
        }
    }
    let cursor = result
        .get("nextCursor")
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .map(str::to_string);
    (out, cursor)
}

fn parse_call_result(result: &Value) -> McpCallResult {
    let content = result
        .get("content")
        .and_then(|v| v.as_array())
        .cloned()
        .unwrap_or_default();
    let is_error = result
        .get("isError")
        .and_then(|v| v.as_bool())
        .unwrap_or(false);
    let mut parts = Vec::new();
    for item in &content {
        if item.get("type").and_then(|v| v.as_str()) == Some("text") {
            if let Some(t) = item.get("text").and_then(|v| v.as_str()) {
                parts.push(t.to_string());
            }
        } else if let Ok(s) = serde_json::to_string(item) {
            parts.push(s);
        }
    }
    let text = if !parts.is_empty() {
        parts.join("\n")
    } else {
        serde_json::to_string(result).unwrap_or_default()
    };
    McpCallResult {
        content,
        is_error,
        text,
    }
}

fn extract_rpc_result(resp: &Value) -> Result<Value, String> {
    if let Some(err) = resp.get("error") {
        let code = err.get("code").and_then(|c| c.as_i64()).unwrap_or(-32000);
        let msg = err
            .get("message")
            .and_then(|m| m.as_str())
            .unwrap_or("MCP error");
        return Err(format!("MCP error {code}: {msg}"));
    }
    resp.get("result")
        .cloned()
        .ok_or_else(|| "MCP response missing result".to_string())
}

// ---------- stdio JSON-RPC 2.0 client ----------

pub struct McpStdioClient {
    child: Child,
    stdin: ChildStdin,
    stdout: BufReader<ChildStdout>,
    next_id: u64,
}

impl McpStdioClient {
    pub async fn spawn(
        command: &str,
        args: &[String],
        extra_env: Option<&BTreeMap<String, String>>,
    ) -> Result<Self, String> {
        let resolved = resolve_command(command);
        let mut cmd = Command::new(&resolved);
        cmd.args(args)
            .env_clear()
            .envs(crate::sandbox::sanitized_env())
            .stdin(Stdio::piped())
            .stdout(Stdio::piped())
            .stderr(Stdio::null())
            .kill_on_drop(true);
        if let Some(env_map) = extra_env {
            for (k, v) in env_map {
                cmd.env(k, v);
            }
        }
        let mut child = cmd.spawn().map_err(|e| {
            if e.kind() == std::io::ErrorKind::NotFound {
                format!("command not found: {command}")
            } else {
                format!("failed to spawn {command}: {e}")
            }
        })?;
        let stdin = child
            .stdin
            .take()
            .ok_or_else(|| "MCP child missing stdin".to_string())?;
        let stdout = child
            .stdout
            .take()
            .ok_or_else(|| "MCP child missing stdout".to_string())?;
        Ok(Self {
            child,
            stdin,
            stdout: BufReader::new(stdout),
            next_id: 1,
        })
    }

    pub async fn notify(&mut self, method: &str, params: Option<Value>) -> Result<(), String> {
        let mut msg = serde_json::Map::new();
        msg.insert("jsonrpc".into(), Value::String("2.0".into()));
        msg.insert("method".into(), Value::String(method.into()));
        if let Some(p) = params {
            msg.insert("params".into(), p);
        }
        let mut line = serde_json::to_string(&Value::Object(msg)).map_err(|e| e.to_string())?;
        line.push('\n');
        self.stdin
            .write_all(line.as_bytes())
            .await
            .map_err(|e| format!("MCP stdin write failed: {e}"))?;
        self.stdin
            .flush()
            .await
            .map_err(|e| format!("MCP stdin flush failed: {e}"))?;
        Ok(())
    }

    pub async fn request(
        &mut self,
        method: &str,
        params: Option<Value>,
        timeout_ms: u64,
    ) -> Result<Value, String> {
        let id = self.next_id;
        self.next_id += 1;

        let mut msg = serde_json::Map::new();
        msg.insert("jsonrpc".into(), Value::String("2.0".into()));
        msg.insert("id".into(), Value::from(id));
        msg.insert("method".into(), Value::String(method.into()));
        if let Some(p) = params {
            msg.insert("params".into(), p);
        }
        let mut wire = serde_json::to_string(&Value::Object(msg)).map_err(|e| e.to_string())?;
        wire.push('\n');

        self.stdin
            .write_all(wire.as_bytes())
            .await
            .map_err(|e| format!("MCP stdin write failed: {e}"))?;
        self.stdin
            .flush()
            .await
            .map_err(|e| format!("MCP stdin flush failed: {e}"))?;

        let read_fut = async {
            let mut line = String::new();
            loop {
                line.clear();
                let n = self
                    .stdout
                    .read_line(&mut line)
                    .await
                    .map_err(|e| format!("MCP stdout read failed: {e}"))?;
                if n == 0 {
                    return Err("MCP server closed stdout before responding".to_string());
                }
                let trimmed = line.trim();
                if trimmed.is_empty() {
                    continue;
                }
                let Ok(val) = serde_json::from_str::<Value>(trimmed) else {
                    continue;
                };
                if val.get("id").and_then(|v| v.as_u64()) == Some(id) {
                    return extract_rpc_result(&val);
                }
            }
        };

        timeout(Duration::from_millis(timeout_ms), read_fut)
            .await
            .map_err(|_| format!("MCP request {method} timed out after {timeout_ms}ms"))?
    }

    pub async fn initialize(&mut self) -> Result<McpServerInfo, String> {
        let res = self
            .request("initialize", Some(initialize_params()), DEFAULT_MCP_TIMEOUT_MS)
            .await?;
        let _ = self.notify("notifications/initialized", None).await;
        Ok(parse_server_info(&res))
    }

    pub async fn list_tools(&mut self) -> Result<Vec<McpToolDef>, String> {
        let mut all = Vec::new();
        let mut cursor: Option<String> = None;
        loop {
            let params = match &cursor {
                Some(c) => Some(json!({ "cursor": c })),
                None => Some(json!({})),
            };
            let res = self
                .request("tools/list", params, DEFAULT_MCP_TIMEOUT_MS)
                .await?;
            let (page, next) = parse_tools_page(&res);
            all.extend(page);
            match next {
                Some(c) => cursor = Some(c),
                None => break,
            }
        }
        Ok(all)
    }

    pub async fn call_tool(&mut self, name: &str, arguments: Value) -> Result<McpCallResult, String> {
        let params = json!({
            "name": name,
            "arguments": arguments,
        });
        let res = self
            .request("tools/call", Some(params), DEFAULT_MCP_TIMEOUT_MS)
            .await?;
        Ok(parse_call_result(&res))
    }

    pub async fn close(&mut self) {
        let _ = self.stdin.shutdown().await;
        let _ = self.child.kill().await;
        let _ = self.child.wait().await;
    }
}

// ---------- Streamable HTTP JSON-RPC 2.0 client ----------

pub struct McpHttpClient {
    url: String,
    headers: BTreeMap<String, String>,
    next_id: AtomicU64,
}

impl McpHttpClient {
    pub fn new(url: impl Into<String>, headers: BTreeMap<String, String>) -> Self {
        Self {
            url: url.into(),
            headers,
            next_id: AtomicU64::new(1),
        }
    }

    pub async fn request(
        &self,
        method: &str,
        params: Option<Value>,
        timeout_ms: u64,
    ) -> Result<Value, String> {
        let id = self.next_id.fetch_add(1, Ordering::Relaxed);
        let mut body = serde_json::Map::new();
        body.insert("jsonrpc".into(), Value::String("2.0".into()));
        body.insert("id".into(), Value::from(id));
        body.insert("method".into(), Value::String(method.into()));
        if let Some(p) = params {
            body.insert("params".into(), p);
        }
        let body_val = Value::Object(body);

        let mut hdr_pairs: Vec<(&str, &str)> = Vec::with_capacity(self.headers.len() + 2);
        let mut has_ctype = false;
        let mut has_accept = false;
        for (k, v) in &self.headers {
            if k.eq_ignore_ascii_case("content-type") {
                has_ctype = true;
            }
            if k.eq_ignore_ascii_case("accept") {
                has_accept = true;
            }
            hdr_pairs.push((k.as_str(), v.as_str()));
        }
        if !has_ctype {
            hdr_pairs.push(("content-type", "application/json"));
        }
        if !has_accept {
            hdr_pairs.push(("accept", "application/json, text/event-stream"));
        }

        let resp = crate::llm::http_post_json(&self.url, &hdr_pairs, &body_val, timeout_ms).await?;
        extract_rpc_result(&resp)
    }

    pub async fn initialize(&self) -> Result<McpServerInfo, String> {
        let res = self
            .request("initialize", Some(initialize_params()), DEFAULT_MCP_TIMEOUT_MS)
            .await?;
        Ok(parse_server_info(&res))
    }

    pub async fn list_tools(&self) -> Result<Vec<McpToolDef>, String> {
        let mut all = Vec::new();
        let mut cursor: Option<String> = None;
        loop {
            let params = match &cursor {
                Some(c) => Some(json!({ "cursor": c })),
                None => Some(json!({})),
            };
            let res = self
                .request("tools/list", params, DEFAULT_MCP_TIMEOUT_MS)
                .await?;
            let (page, next) = parse_tools_page(&res);
            all.extend(page);
            match next {
                Some(c) => cursor = Some(c),
                None => break,
            }
        }
        Ok(all)
    }

    pub async fn call_tool(&self, name: &str, arguments: Value) -> Result<McpCallResult, String> {
        let params = json!({
            "name": name,
            "arguments": arguments,
        });
        let res = self
            .request("tools/call", Some(params), DEFAULT_MCP_TIMEOUT_MS)
            .await?;
        Ok(parse_call_result(&res))
    }
}

// ---------- Unified MCP client ----------

pub enum McpClient {
    Stdio(McpStdioClient),
    Http(McpHttpClient),
}

impl McpClient {
    pub async fn connect(cfg: &McpServerConfig) -> Result<Self, String> {
        if cfg.enabled == Some(false) {
            return Err("MCP server is disabled".to_string());
        }
        if let Some(ref url) = cfg.url {
            if !url.is_empty() {
                return Ok(Self::Http(McpHttpClient::new(
                    url.clone(),
                    cfg.headers.clone().unwrap_or_default(),
                )));
            }
        }
        if let Some(ref cmd) = cfg.command {
            if !cmd.is_empty() {
                let args = cfg.args.as_deref().unwrap_or(&[]);
                let client = McpStdioClient::spawn(cmd, args, cfg.env.as_ref()).await?;
                return Ok(Self::Stdio(client));
            }
        }
        Err("MCP server config has neither url nor command".to_string())
    }

    pub async fn initialize(&mut self) -> Result<McpServerInfo, String> {
        match self {
            Self::Stdio(c) => c.initialize().await,
            Self::Http(c) => c.initialize().await,
        }
    }

    pub async fn list_tools(&mut self) -> Result<Vec<McpToolDef>, String> {
        match self {
            Self::Stdio(c) => c.list_tools().await,
            Self::Http(c) => c.list_tools().await,
        }
    }

    pub async fn call_tool(&mut self, name: &str, arguments: Value) -> Result<McpCallResult, String> {
        match self {
            Self::Stdio(c) => c.call_tool(name, arguments).await,
            Self::Http(c) => c.call_tool(name, arguments).await,
        }
    }

    pub async fn close(&mut self) {
        if let Self::Stdio(c) = self {
            c.close().await;
        }
    }
}

// ---------- Config & CLI management (mcp list|add|remove|enable|disable|doctor) ----------

pub fn validate_server_name(name: &str) -> Result<(), String> {
    if name.is_empty()
        || !name
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '.' || c == '-')
    {
        return Err(format!("bad server name {name}"));
    }
    Ok(())
}

pub fn parse_kv(items: &[String], sep: char) -> Result<BTreeMap<String, String>, String> {
    let mut out = BTreeMap::new();
    for item in items {
        let Some((k, v)) = item.split_once(sep) else {
            let label = if sep == '=' {
                "env KEY=value"
            } else {
                "header \"Name: value\""
            };
            return Err(format!("bad {label}: {item}"));
        };
        let key = k.trim();
        if key.is_empty() {
            let label = if sep == '=' {
                "env KEY=value"
            } else {
                "header \"Name: value\""
            };
            return Err(format!("bad {label}: {item}"));
        }
        out.insert(key.to_string(), v.trim().to_string());
    }
    Ok(out)
}

pub fn format_mcp_line(name: &str, m: &McpServerConfig) -> String {
    let is_http = m.url.as_ref().is_some_and(|u| !u.is_empty());
    let what = if let Some(ref url) = m.url {
        url.clone()
    } else {
        let mut parts = Vec::new();
        if let Some(ref cmd) = m.command {
            parts.push(cmd.as_str());
        }
        if let Some(ref args) = m.args {
            parts.extend(args.iter().map(String::as_str));
        }
        parts.join(" ")
    };
    let kind = if is_http { "http" } else { "stdio" };
    let state = if m.enabled == Some(false) {
        "disabled"
    } else {
        "enabled "
    };
    let env_part = m
        .env
        .as_ref()
        .filter(|e| !e.is_empty())
        .map(|e| format!("  env: {}", e.keys().cloned().collect::<Vec<_>>().join(",")))
        .unwrap_or_default();
    let hdr_part = m
        .headers
        .as_ref()
        .filter(|h| !h.is_empty())
        .map(|h| {
            format!(
                "  headers: {}",
                h.keys().cloned().collect::<Vec<_>>().join(",")
            )
        })
        .unwrap_or_default();
    format!("{name:<18} {kind:<6} {state}  {what}{env_part}{hdr_part}")
}

pub fn build_server_config(
    target: &str,
    args: &[String],
    transport: Option<&str>,
    env_items: &[String],
    header_items: &[String],
) -> Result<(McpServerConfig, Option<String>), String> {
    let inferred = if target.starts_with("http://") || target.starts_with("https://") {
        "http"
    } else {
        "stdio"
    };
    let kind = transport.unwrap_or(inferred);
    if kind == "sse" {
        return Err("sse transport is not supported; use http (streamable HTTP)".to_string());
    }
    if kind != "stdio" && kind != "http" {
        return Err("transport must be stdio or http".to_string());
    }
    let mut warning = None;
    if kind == "http" {
        let parsed = Url::parse(target).map_err(|_| format!("bad URL {target}"))?;
        if parsed.scheme() != "http" && parsed.scheme() != "https" {
            return Err(format!("bad URL {target}"));
        }
        let host = parsed.host_str().unwrap_or("");
        if parsed.scheme() == "http" && host != "localhost" && host != "127.0.0.1" && host != "::1" && !host.starts_with("127.") {
            warning = Some("warning: plain http to a remote host".to_string());
        }
        let headers = if header_items.is_empty() {
            None
        } else {
            Some(parse_kv(header_items, ':')?)
        };
        Ok((
            McpServerConfig {
                kind: Some("http".into()),
                url: Some(target.to_string()),
                headers,
                ..Default::default()
            },
            warning,
        ))
    } else {
        let env = if env_items.is_empty() {
            None
        } else {
            Some(parse_kv(env_items, '=')?)
        };
        Ok((
            McpServerConfig {
                kind: Some("stdio".into()),
                command: Some(target.to_string()),
                args: Some(args.to_vec()),
                env,
                ..Default::default()
            },
            None,
        ))
    }
}

pub fn add_server(
    cfg: &mut BsConfig,
    name: &str,
    target: &str,
    args: &[String],
    transport: Option<&str>,
    env_items: &[String],
    header_items: &[String],
) -> Result<(McpServerConfig, Option<String>), String> {
    validate_server_name(name)?;
    let (m, warning) = build_server_config(target, args, transport, env_items, header_items)?;
    cfg.mcp_servers.insert(name.to_string(), m.clone());
    Ok((m, warning))
}

pub fn remove_server(cfg: &mut BsConfig, name: &str) -> Result<(), String> {
    if cfg.mcp_servers.remove(name).is_none() {
        return Err(format!("no MCP server {name}"));
    }
    Ok(())
}

pub fn set_server_enabled(cfg: &mut BsConfig, name: &str, enabled: bool) -> Result<(), String> {
    let Some(entry) = cfg.mcp_servers.get_mut(name) else {
        return Err(format!("no MCP server {name}"));
    };
    entry.enabled = Some(enabled);
    Ok(())
}

pub async fn probe_mcp(m: &McpServerConfig) -> (bool, String) {
    if m.enabled == Some(false) {
        return (true, "disabled".to_string());
    }
    if let Some(ref url) = m.url {
        if !url.is_empty() {
            let client = McpHttpClient::new(url.clone(), m.headers.clone().unwrap_or_default());
            return match client
                .request("initialize", Some(initialize_params()), PROBE_TIMEOUT_MS)
                .await
            {
                Ok(res) => {
                    let info = parse_server_info(&res);
                    let suffix = info
                        .name
                        .as_deref()
                        .map(|n| format!(" · server {n}"))
                        .unwrap_or_default();
                    (true, format!("http ok{suffix}"))
                }
                Err(e) => (false, e),
            };
        }
    }
    let Some(ref cmd) = m.command else {
        return (false, "missing command or url".to_string());
    };
    let args = m.args.as_deref().unwrap_or(&[]);
    let mut client = match McpStdioClient::spawn(cmd, args, m.env.as_ref()).await {
        Ok(c) => c,
        Err(e) => return (false, e),
    };
    let res = match client
        .request("initialize", Some(initialize_params()), PROBE_TIMEOUT_MS)
        .await
    {
        Ok(r) => {
            let info = parse_server_info(&r);
            let suffix = info
                .name
                .as_deref()
                .map(|n| format!(" · server {n}"))
                .unwrap_or_default();
            (true, format!("stdio initialize ok{suffix}"))
        }
        Err(e) => (false, format!("no initialize response ({e})")),
    };
    client.close().await;
    res
}

pub async fn doctor_servers(cfg: &BsConfig, filter_name: Option<&str>) -> Result<Vec<McpProbeResult>, String> {
    let mut results = Vec::new();
    if let Some(name) = filter_name {
        let m = cfg
            .mcp_servers
            .get(name)
            .ok_or_else(|| format!("no MCP server {name}"))?;
        let (ok, detail) = probe_mcp(m).await;
        results.push(McpProbeResult {
            name: name.to_string(),
            ok,
            detail,
        });
    } else {
        for (name, m) in &cfg.mcp_servers {
            let (ok, detail) = probe_mcp(m).await;
            results.push(McpProbeResult {
                name: name.clone(),
                ok,
                detail,
            });
        }
    }
    Ok(results)
}

pub fn masked_mcp_view(cfg: &BsConfig) -> Value {
    let mut view = settings_view(cfg);
    if let Some(servers) = view.get_mut("mcpServers").and_then(|v| v.as_object_mut()) {
        for (_name, s) in servers.iter_mut() {
            for field in ["env", "headers"] {
                if let Some(obj) = s.get_mut(field).and_then(|v| v.as_object_mut()) {
                    for (_k, v) in obj.iter_mut() {
                        *v = Value::String("••••".to_string());
                    }
                }
            }
        }
    }
    view.get("mcpServers").cloned().unwrap_or_else(|| json!({}))
}

pub async fn run_mcp_cli(args: &[String], json_out: bool) -> Result<i32, String> {
    let sub = args.first().map(String::as_str).unwrap_or("list");
    let mut cfg = load_config();
    match sub {
        "list" | "ls" => {
            if json_out {
                println!(
                    "{}",
                    serde_json::to_string_pretty(&masked_mcp_view(&cfg)).unwrap_or_default()
                );
                return Ok(0);
            }
            if cfg.mcp_servers.is_empty() {
                println!("no MCP servers · add one: {COMMAND} mcp add <name> <command|url> [args…]");
                return Ok(0);
            }
            for (n, m) in &cfg.mcp_servers {
                println!("{}", format_mcp_line(n, m));
            }
            Ok(0)
        }
        "add" => {
            let mut transport: Option<String> = None;
            let mut scope: Option<String> = None;
            let mut env_items: Vec<String> = Vec::new();
            let mut header_items: Vec<String> = Vec::new();
            let mut pos: Vec<String> = Vec::new();
            let mut i = 1;
            while i < args.len() {
                let a = &args[i];
                if (a == "-t" || a == "--transport") && i + 1 < args.len() {
                    transport = Some(args[i + 1].clone());
                    i += 2;
                } else if a == "--scope" && i + 1 < args.len() {
                    scope = Some(args[i + 1].clone());
                    i += 2;
                } else if (a == "-e" || a == "--env") && i + 1 < args.len() {
                    env_items.push(args[i + 1].clone());
                    i += 2;
                } else if (a == "-H" || a == "--header") && i + 1 < args.len() {
                    header_items.push(args[i + 1].clone());
                    i += 2;
                } else {
                    pos.push(a.clone());
                    i += 1;
                }
            }
            if let Some(sc) = scope {
                if sc != "user" {
                    return Err("only user scope is supported (servers live in the BS settings file)".into());
                }
            }
            if pos.len() < 2 {
                return Err(format!(
                    "usage: {COMMAND} mcp add <name> <command|url> [args…] [-t stdio|http] [-e KEY=value]… [-H \"Name: value\"]…"
                ));
            }
            let name = &pos[0];
            let target = &pos[1];
            let extra_args = &pos[2..];
            let (m, warning) = add_server(
                &mut cfg,
                name,
                target,
                extra_args,
                transport.as_deref(),
                &env_items,
                &header_items,
            )?;
            if let Some(w) = warning {
                eprintln!("{w}");
            }
            save_config(&cfg)?;
            println!(
                "added MCP server {}\n(available in new sessions; MCP tools run outside the shell sandbox, approve them like any tool)",
                format_mcp_line(name, &m)
            );
            Ok(0)
        }
        "remove" | "rm" => {
            let name = args.get(1).map(String::as_str).unwrap_or("");
            if name.is_empty() {
                return Err("no MCP server ".to_string());
            }
            remove_server(&mut cfg, name)?;
            save_config(&cfg)?;
            println!("removed MCP server {name}");
            Ok(0)
        }
        "enable" | "disable" => {
            let name = args.get(1).map(String::as_str).unwrap_or("");
            if name.is_empty() {
                return Err("no MCP server ".to_string());
            }
            set_server_enabled(&mut cfg, name, sub == "enable")?;
            save_config(&cfg)?;
            println!("{sub}d MCP server {name}");
            Ok(0)
        }
        "doctor" => {
            let filter = args.get(1).map(String::as_str);
            let results = doctor_servers(&cfg, filter).await?;
            if json_out {
                println!(
                    "{}",
                    serde_json::to_string_pretty(&results).unwrap_or_default()
                );
            } else if results.is_empty() {
                println!("no MCP servers configured");
            } else {
                for r in &results {
                    let tag = if r.ok { "ok  " } else { "NO  " };
                    println!("{tag} {:<18} {}", r.name, r.detail);
                }
            }
            if results.iter().any(|r| !r.ok) {
                Ok(1)
            } else {
                Ok(0)
            }
        }
        _ => Err(format!(
            "unknown mcp subcommand {sub} (list | add | remove | enable | disable | doctor)"
        )),
    }
}

/// Check if an executable exists on PATH (used in tests/diagnostics).
pub fn has_executable(cmd: &str) -> bool {
    let resolved = resolve_command(cmd);
    Path::new(&resolved).is_file()
}

#[cfg(test)]
mod tests {
    use super::*;

    const MOCK_STDIO_MCP_PY: &str = r#"
import json, sys

for raw in sys.stdin:
    line = raw.strip()
    if not line:
        continue
    req = json.loads(line)
    method = req.get("method")
    rid = req.get("id")
    if rid is None:
        continue
    if method == "initialize":
        resp = {
            "jsonrpc": "2.0",
            "id": rid,
            "result": {
                "protocolVersion": "2025-06-18",
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "py-mock-mcp", "version": "0.1.0"},
            },
        }
    elif method == "tools/list":
        resp = {
            "jsonrpc": "2.0",
            "id": rid,
            "result": {
                "tools": [
                    {
                        "name": "add_nums",
                        "description": "Add a and b",
                        "inputSchema": {
                            "type": "object",
                            "properties": {
                                "a": {"type": "integer"},
                                "b": {"type": "integer"}
                            }
                        }
                    }
                ]
            },
        }
    elif method == "tools/call":
        params = req.get("params", {})
        args = params.get("arguments", {})
        if params.get("name") == "add_nums":
            total = int(args.get("a", 0)) + int(args.get("b", 0))
            resp = {
                "jsonrpc": "2.0",
                "id": rid,
                "result": {
                    "content": [{"type": "text", "text": str(total)}],
                    "isError": False,
                },
            }
        else:
            resp = {
                "jsonrpc": "2.0",
                "id": rid,
                "error": {"code": -32601, "message": "unknown tool"},
            }
    else:
        resp = {
            "jsonrpc": "2.0",
            "id": rid,
            "error": {"code": -32601, "message": "method not found"},
        }
    sys.stdout.write(json.dumps(resp) + "\n")
    sys.stdout.flush()
"#;

    #[tokio::test]
    async fn stdio_mcp_initialize_list_and_call() {
        if !has_executable("python3") {
            return;
        }
        let args = vec!["-u".to_string(), "-c".to_string(), MOCK_STDIO_MCP_PY.to_string()];
        let mut client = McpStdioClient::spawn("python3", &args, None).await.unwrap();

        let info = client.initialize().await.unwrap();
        assert_eq!(info.name.as_deref(), Some("py-mock-mcp"));
        assert_eq!(info.version.as_deref(), Some("0.1.0"));

        let tools = client.list_tools().await.unwrap();
        assert_eq!(tools.len(), 1);
        assert_eq!(tools[0].name, "add_nums");

        let res = client
            .call_tool("add_nums", json!({"a": 19, "b": 23}))
            .await
            .unwrap();
        assert!(!res.is_error);
        assert_eq!(res.text, "42");

        client.close().await;
    }

    #[tokio::test]
    async fn probe_mcp_handles_disabled_and_stdio() {
        let disabled = McpServerConfig {
            command: Some("nonexistent".into()),
            enabled: Some(false),
            ..Default::default()
        };
        assert_eq!(probe_mcp(&disabled).await, (true, "disabled".to_string()));

        if has_executable("python3") {
            let py_srv = McpServerConfig {
                kind: Some("stdio".into()),
                command: Some("python3".into()),
                args: Some(vec!["-u".into(), "-c".into(), MOCK_STDIO_MCP_PY.into()]),
                ..Default::default()
            };
            let (ok, detail) = probe_mcp(&py_srv).await;
            assert!(ok, "probe failed: {detail}");
            assert!(detail.contains("py-mock-mcp"), "unexpected detail: {detail}");
        }
    }

    #[test]
    fn mcp_config_crud_and_masking() {
        let mut cfg = BsConfig::default();
        let (srv, warn) = add_server(
            &mut cfg,
            "local-fs",
            "npx",
            &["-y".into(), "fs-mcp".into()],
            None,
            &["API_KEY=secret123".into()],
            &[],
        )
        .unwrap();
        assert!(warn.is_none());
        assert_eq!(srv.kind.as_deref(), Some("stdio"));
        assert_eq!(srv.env.as_ref().unwrap().get("API_KEY").unwrap(), "secret123");

        let (_, remote_warn) = add_server(
            &mut cfg,
            "remote",
            "http://example.com/mcp",
            &[],
            Some("http"),
            &[],
            &["Authorization: Bearer tok".into()],
        )
        .unwrap();
        assert!(remote_warn.is_some());

        let masked = masked_mcp_view(&cfg);
        assert_eq!(masked["local-fs"]["env"]["API_KEY"], Value::String("••••".into()));
        assert_eq!(
            masked["remote"]["headers"]["Authorization"],
            Value::String("••••".into())
        );

        set_server_enabled(&mut cfg, "local-fs", false).unwrap();
        assert_eq!(cfg.mcp_servers["local-fs"].enabled, Some(false));
        assert!(format_mcp_line("local-fs", &cfg.mcp_servers["local-fs"]).contains("disabled"));

        remove_server(&mut cfg, "local-fs").unwrap();
        assert!(!cfg.mcp_servers.contains_key("local-fs"));
        assert!(remove_server(&mut cfg, "missing").is_err());
    }
}
