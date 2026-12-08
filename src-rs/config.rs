use crate::providers::{bs_key_env, preset};
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::fs;
use std::io::Write;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};

pub const ROUTING_VARIANTS: &[&str] = &["nitro", "floor", "exacto"];
pub const REASONING_EFFORTS: &[&str] = &["off", "minimal", "low", "medium", "high", "xhigh", "max"];
pub const DEFAULT_FREE_CHAIN: &[&str] = &[
    "poolside/laguna-s-2.1:free",
    "recursive/flint-v1.0:free",
    "nvidia/nemotron-3-ultra-550b-a55b:free",
    "nvidia/nemotron-3.5-super-vl:free",
    "google/gemma-4-31b-it:free",
    "poolside/laguna-xs-2.1:free",
];

#[derive(Clone, Debug)]
pub struct BsPaths {
    pub home: PathBuf,
    pub config: PathBuf,
    pub keys: PathBuf,
    pub harness_home: PathBuf,
    pub logs: PathBuf,
    pub user_skills: PathBuf,
    pub cache: PathBuf,
    pub kv_cache: PathBuf,
    pub splash_kv_cache: PathBuf,
    pub peer_sync_state: PathBuf,
    pub peer_tokens: PathBuf,
    pub peerd_cert: PathBuf,
    pub peerd_key: PathBuf,
    pub sync_backups: PathBuf,
    pub session_titles: PathBuf,
    pub session_index: PathBuf,
    pub update_check: PathBuf,
}

pub fn bs_home() -> PathBuf {
    if let Ok(v) = env::var("BS_HOME") {
        if !v.trim().is_empty() {
            return PathBuf::from(v);
        }
    }
    dirs::home_dir()
        .unwrap_or_else(|| PathBuf::from("."))
        .join(".bs")
}

pub fn harness_dir() -> Option<PathBuf> {
    if let Ok(v) = env::var("BS_HARNESS_HOME") {
        if !v.trim().is_empty() {
            return Some(PathBuf::from(v));
        }
    }
    let home = dirs::home_dir()?;
    if let Ok(bs_env) = env::var("BS_HOME") {
        if !bs_env.trim().is_empty() && PathBuf::from(&bs_env) != home.join(".bs") {
            return None;
        }
    }
    Some(home.join(".dsh"))
}

pub fn paths() -> BsPaths {
    let home = bs_home();
    let cache = home.join("cache");
    BsPaths {
        config: home.join("config.json"),
        keys: home.join("keys.json"),
        harness_home: home.join("harness"),
        logs: home.join("logs"),
        user_skills: home.join("skills"),
        kv_cache: home.join("kv-cache"),
        splash_kv_cache: home.join("kv-cache-splash"),
        peer_sync_state: home.join("peer-sync-state.json"),
        peer_tokens: home.join("peer-tokens.json"),
        peerd_cert: home.join("peerd-cert.pem"),
        peerd_key: home.join("peerd-key.pem"),
        sync_backups: home.join("sync-backups"),
        session_titles: home.join("session-titles.json"),
        session_index: cache.join("session-index.json"),
        update_check: cache.join("update-check.json"),
        cache,
        home,
    }
}

pub fn ensure_home() {
    let p = paths();
    for d in [&p.home, &p.harness_home, &p.logs, &p.user_skills, &p.cache, &p.kv_cache] {
        if !d.exists() {
            let _ = fs::create_dir_all(d);
        }
        let _ = fs::set_permissions(d, fs::Permissions::from_mode(0o700));
    }
}

pub fn write_atomic(file: &Path, content: &[u8], mode: u32) -> Result<(), String> {
    ensure_home();
    if let Some(parent) = file.parent() {
        fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
    }
    let tmp = file.with_extension(format!("tmp.{}", std::process::id()));
    {
        let mut f = fs::File::create(&tmp).map_err(|e| format!("create {}: {e}", tmp.display()))?;
        f.write_all(content).map_err(|e| format!("write {}: {e}", tmp.display()))?;
        let _ = f.set_permissions(fs::Permissions::from_mode(mode));
    }
    fs::rename(&tmp, file).map_err(|e| format!("rename {}: {e}", file.display()))?;
    let _ = fs::set_permissions(file, fs::Permissions::from_mode(mode));
    Ok(())
}

pub fn write_json_atomic<T: Serialize>(file: &Path, value: &T, mode: u32) -> Result<(), String> {
    let mut s = serde_json::to_string_pretty(value).map_err(|e| e.to_string())?;
    s.push('\n');
    write_atomic(file, s.as_bytes(), mode)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum SandboxPreset {
    ReadOnly,
    WorkspaceWrite,
    DangerFullAccess,
}

impl SandboxPreset {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::ReadOnly => "read-only",
            Self::WorkspaceWrite => "workspace-write",
            Self::DangerFullAccess => "danger-full-access",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum PermissionPolicy {
    Ask,
    Allow,
    Reject,
}

#[derive(Clone, Copy, Debug)]
pub struct ModeDef {
    pub id: &'static str,
    pub label: &'static str,
    pub harness_preset: SandboxPreset,
    pub permission: PermissionPolicy,
    pub cycle: bool,
    pub blurb: &'static str,
}

pub const PLAN_GUIDANCE: &str = "You are in BS plan mode. Explore and design before anything is executed. Use only non-mutating reads, searches, and checks to ground the plan in the actual repository. Do not edit or write files, change configuration, install packages, or commit. Writes are blocked by a read-only sandbox. Finish with a decision-complete plan in markdown that starts with a # title: goal and success criteria, changes grouped by file or subsystem, edge cases, tests, and explicit assumptions. The user switches BS to ask or auto mode to carry the plan out.";

pub const MODES: &[ModeDef] = &[
    ModeDef {
        id: "plan",
        label: "PLAN",
        harness_preset: SandboxPreset::ReadOnly,
        permission: PermissionPolicy::Reject,
        cycle: true,
        blurb: "read-only sandbox, plans before acting",
    },
    ModeDef {
        id: "ask",
        label: "ASK",
        harness_preset: SandboxPreset::WorkspaceWrite,
        permission: PermissionPolicy::Ask,
        cycle: true,
        blurb: "asks before file edits and shell commands",
    },
    ModeDef {
        id: "auto",
        label: "AUTO",
        harness_preset: SandboxPreset::WorkspaceWrite,
        permission: PermissionPolicy::Allow,
        cycle: true,
        blurb: "edits in the workspace, auto-approves (network and sandbox escalation still ask)",
    },
    ModeDef {
        id: "always-approve",
        label: "ALWAYS-APPROVE",
        harness_preset: SandboxPreset::DangerFullAccess,
        permission: PermissionPolicy::Allow,
        cycle: true,
        blurb: "no sandbox, no approvals (danger-full-access, unsandboxed)",
    },
    ModeDef {
        id: "dont-ask",
        label: "DONT-ASK",
        harness_preset: SandboxPreset::WorkspaceWrite,
        permission: PermissionPolicy::Reject,
        cycle: false,
        blurb: "edits in the workspace, declines every approval prompt",
    },
];

pub fn resolve_mode_id(id: &str) -> Option<&'static str> {
    match id.trim().to_ascii_lowercase().as_str() {
        "plan" | "read-only" | "readonly" => Some("plan"),
        "ask" | "default" | "normal" => Some("ask"),
        "auto" | "agent" | "acceptedits" | "accept-edits" => Some("auto"),
        "always-approve" | "alwaysapprove" | "yolo" | "bypasspermissions" | "bypass-permissions"
        | "danger-full-access" | "full-access" => Some("always-approve"),
        "dont-ask" | "dontask" => Some("dont-ask"),
        _ => None,
    }
}

pub fn get_mode(id: &str) -> &'static ModeDef {
    let canonical = resolve_mode_id(id).unwrap_or("ask");
    MODES.iter().find(|m| m.id == canonical).unwrap_or(&MODES[1])
}

pub fn next_mode(id: &str) -> &'static ModeDef {
    const CYCLE: &[&str] = &["ask", "plan", "auto", "always-approve"];
    let cur = get_mode(id).id;
    let next = match CYCLE.iter().position(|&c| c == cur) {
        Some(i) => CYCLE[(i + 1) % CYCLE.len()],
        None => "plan",
    };
    get_mode(next)
}

pub fn resolve_sandbox(name: &str) -> Option<&'static str> {
    match name.trim().to_ascii_lowercase().as_str() {
        "workspace" | "workspace-write" => Some("workspace"),
        "read-only" | "readonly" => Some("read-only"),
        "strict" => Some("strict"),
        "off" | "none" | "danger-full-access" | "full-access" => Some("off"),
        _ => None,
    }
}

pub fn preset_for(mode: &ModeDef, sandbox: &str) -> SandboxPreset {
    if mode.id == "plan" || mode.id == "always-approve" {
        return mode.harness_preset;
    }
    match resolve_sandbox(sandbox) {
        Some("workspace") => SandboxPreset::WorkspaceWrite,
        Some("read-only") | Some("strict") => SandboxPreset::ReadOnly,
        Some("off") => SandboxPreset::DangerFullAccess,
        _ => mode.harness_preset,
    }
}

pub fn is_strict(sandbox: &str) -> bool {
    resolve_sandbox(sandbox) == Some("strict")
}

pub fn resolve_effort(e: &str) -> String {
    let v = e.trim().to_ascii_lowercase();
    if v == "default" {
        String::new()
    } else if v == "none" {
        "off".to_string()
    } else {
        v
    }
}

pub fn effort_label(e: &str) -> &str {
    if e.is_empty() { "default" } else { e }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SshTunnelConfig {
    pub host: String,
    pub remote_port: u16,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub remote_host: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub local_port: Option<u16>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct PeerConfig {
    pub ssh: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fallback_ssh: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub remote_home: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub path_map: Option<BTreeMap<String, String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub auto_sync: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub last_sync_at: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub peerd_url: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub peerd_fingerprint: Option<String>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq)]
#[serde(rename_all = "camelCase")]
pub struct ProviderConfig {
    #[serde(rename = "baseURL", default)]
    pub base_url: String,
    #[serde(default)]
    pub models: Vec<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fallback_models: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub vision: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reasoning: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub reasoning_levels: Option<BTreeMap<String, Vec<String>>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub preset: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub no_key: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub key_env: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub api: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub headers: Option<BTreeMap<String, String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub context_windows: Option<BTreeMap<String, usize>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub max_tokens: Option<BTreeMap<String, usize>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub native: Option<bool>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub ssh_tunnel: Option<SshTunnelConfig>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentModelOption {
    pub name: String,
    pub model: String,
    pub note: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentEffortOption {
    pub name: String,
    pub effort: String,
    pub note: String,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentModelConfig {
    pub mode: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub model: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub options: Option<Vec<SubagentModelOption>>,
}

impl Default for SubagentModelConfig {
    fn default() -> Self {
        Self {
            mode: "inherit".to_string(),
            model: None,
            options: None,
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct SubagentEffortConfig {
    pub mode: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub effort: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub options: Option<Vec<SubagentEffortOption>>,
}

impl Default for SubagentEffortConfig {
    fn default() -> Self {
        Self {
            mode: "inherit".to_string(),
            effort: None,
            options: None,
        }
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct McpServerConfig {
    #[serde(rename = "type", default, skip_serializing_if = "Option::is_none")]
    pub kind: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub command: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub args: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub env: Option<BTreeMap<String, String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub url: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub headers: Option<BTreeMap<String, String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub enabled: Option<bool>,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct PermissionsConfig {
    #[serde(default)]
    pub allow: Vec<String>,
    #[serde(default)]
    pub deny: Vec<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default, rename_all = "camelCase")]
pub struct BsConfig {
    pub provider: String,
    pub model: String,
    pub mode: String,
    pub effort: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub fallback_models: Option<Vec<String>>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub vision_model: Option<String>,
    pub model_variant: String,
    pub subagent_model: SubagentModelConfig,
    pub subagent_effort: SubagentEffortConfig,
    pub providers: BTreeMap<String, ProviderConfig>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub peers: Option<BTreeMap<String, PeerConfig>>,
    pub openrouter_models: Vec<String>,
    pub agents_skills: bool,
    pub max_steps: usize,
    pub max_repeat_tool_calls: usize,
    pub max_subagents: usize,
    pub max_agents: usize,
    pub kv_cache_ttl: u64,
    pub compact_threshold: usize,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub auto_continue: Option<usize>,
    pub update_check: bool,
    pub update_channel: String,
    pub harness_mode: String,
    pub team: bool,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub web_tools: Option<bool>,
    pub web_model: String,
    pub sandbox: String,
    pub tool_network: bool,
    pub mcp_servers: BTreeMap<String, McpServerConfig>,
    pub permissions: PermissionsConfig,
    pub rules: String,
    pub show_thinking: bool,
    pub remember_tool_approvals: bool,
    pub plan_mode: bool,
    pub show_tips: bool,
    pub default_selected_permission: String,
    pub approval_key_window_ms: u64,
    #[serde(skip)]
    pub project_file: Option<PathBuf>,
    #[serde(skip)]
    pub project_warnings: Vec<String>,
}

impl Default for BsConfig {
    fn default() -> Self {
        Self {
            provider: "openrouter".to_string(),
            model: "poolside/laguna-s-2.1:free".to_string(),
            mode: "ask".to_string(),
            effort: String::new(),
            fallback_models: None,
            vision_model: None,
            model_variant: String::new(),
            subagent_model: SubagentModelConfig::default(),
            subagent_effort: SubagentEffortConfig::default(),
            providers: BTreeMap::new(),
            peers: None,
            openrouter_models: Vec::new(),
            agents_skills: false,
            max_steps: 0,
            max_repeat_tool_calls: 0,
            max_subagents: 40,
            max_agents: 0,
            kv_cache_ttl: 24,
            compact_threshold: 0,
            auto_continue: Some(5),
            update_check: true,
            update_channel: "stable".to_string(),
            harness_mode: "ptc".to_string(),
            team: true,
            web_tools: None,
            web_model: String::new(),
            sandbox: String::new(),
            tool_network: false,
            mcp_servers: BTreeMap::new(),
            permissions: PermissionsConfig::default(),
            rules: String::new(),
            show_thinking: true,
            remember_tool_approvals: true,
            plan_mode: true,
            show_tips: false,
            default_selected_permission: "allow".to_string(),
            approval_key_window_ms: 250,
            project_file: None,
            project_warnings: Vec::new(),
        }
    }
}

pub fn load_config() -> BsConfig {
    let p = paths();
    let Ok(raw) = fs::read_to_string(&p.config) else {
        return BsConfig::default();
    };
    serde_json::from_str::<BsConfig>(&raw).unwrap_or_default()
}

pub fn save_config(cfg: &BsConfig) -> Result<(), String> {
    let p = paths();
    let val = serde_json::to_value(cfg).map_err(|e| e.to_string())?;
    let def = serde_json::to_value(BsConfig::default()).map_err(|e| e.to_string())?;
    let existing: BTreeMap<String, Value> = fs::read_to_string(&p.config)
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default();
    let mut out = serde_json::Map::new();
    if let (Some(obj), Some(dobj)) = (val.as_object(), def.as_object()) {
        for (k, v) in obj {
            let is_default = dobj.get(k) == Some(v);
            if !is_default || existing.contains_key(k) {
                out.insert(k.clone(), v.clone());
            }
        }
    }
    write_json_atomic(&p.config, &Value::Object(out), 0o600)
}

pub fn find_project_config_file(cwd: &Path) -> Option<PathBuf> {
    let mut cur = fs::canonicalize(cwd).unwrap_or_else(|_| cwd.to_path_buf());
    let home = dirs::home_dir();
    loop {
        if home.as_deref() == Some(cur.as_path()) {
            break;
        }
        let cand = cur.join(".bs").join("config.json");
        if cand.is_file() {
            return Some(cand);
        }
        if !cur.pop() {
            break;
        }
    }
    None
}

pub fn apply_env_overrides(cfg: &mut BsConfig) {
    let truthy = |v: &str| matches!(v.trim().to_ascii_lowercase().as_str(), "1" | "true" | "yes" | "on");
    if let Ok(v) = env::var("BS_PROVIDER") {
        if !v.trim().is_empty() {
            cfg.provider = v.trim().to_string();
        }
    }
    if let Ok(v) = env::var("BS_MODEL") {
        if !v.trim().is_empty() {
            let s = v.trim();
            if let Some((p, m)) = s.split_once(':') {
                if !p.is_empty() && (p == "openrouter" || cfg.providers.contains_key(p)) {
                    cfg.provider = p.to_string();
                    cfg.model = m.to_string();
                } else {
                    cfg.model = s.to_string();
                }
            } else {
                cfg.model = s.to_string();
            }
        }
    }
    if let Ok(v) = env::var("BS_VISION_MODEL") {
        if !v.trim().is_empty() {
            cfg.vision_model = Some(v.trim().to_string());
        }
    }
    if let Ok(v) = env::var("BS_MODEL_VARIANT") {
        let lv = v.trim().to_ascii_lowercase();
        if ROUTING_VARIANTS.contains(&lv.as_str()) {
            cfg.model_variant = lv;
        }
    }
    if let Ok(v) = env::var("BS_EFFORT") {
        let e = resolve_effort(&v);
        if e.is_empty() || REASONING_EFFORTS.contains(&e.as_str()) {
            cfg.effort = e;
        }
    }
    if let Ok(v) = env::var("BS_PERMISSION_MODE") {
        if let Some(m) = resolve_mode_id(&v) {
            cfg.mode = m.to_string();
        }
    }
    if let Ok(v) = env::var("BS_SANDBOX") {
        if let Some(s) = resolve_sandbox(&v) {
            cfg.sandbox = s.to_string();
        }
    }
    if let Ok(v) = env::var("BS_TOOL_NETWORK") {
        cfg.tool_network = truthy(&v);
    }
    if let Ok(v) = env::var("BS_MAX_AGENTS") {
        if let Ok(n) = v.trim().parse::<usize>() {
            cfg.max_agents = n;
        }
    }
    if let Ok(v) = env::var("BS_KV_CACHE_TTL") {
        if let Ok(n) = v.trim().parse::<u64>() {
            cfg.kv_cache_ttl = n;
        }
    }
    if let Ok(v) = env::var("BS_COMPACT_THRESHOLD") {
        if let Ok(n) = v.trim().parse::<usize>() {
            cfg.compact_threshold = n;
        }
    }
    if let Ok(v) = env::var("BS_AGENTS_SKILLS") {
        cfg.agents_skills = truthy(&v);
    }
    if let Ok(v) = env::var("BSCODE_NO_UPDATE_CHECK") {
        if truthy(&v) {
            cfg.update_check = false;
        }
    }
    if let Ok(v) = env::var("BSCODE_UPDATE_CHANNEL") {
        if v.trim() == "beta" || v.trim() == "stable" {
            cfg.update_channel = v.trim().to_string();
        }
    }
}

pub fn effective_config(cwd: &Path) -> BsConfig {
    let mut cfg = load_config();
    if let Some(pf) = find_project_config_file(cwd) {
        if let Ok(raw) = fs::read_to_string(&pf) {
            if let Ok(Value::Object(map)) = serde_json::from_str::<Value>(&raw) {
                if let Ok(mut cur_val) = serde_json::to_value(&cfg) {
                    if let Some(cobj) = cur_val.as_object_mut() {
                        for (k, v) in map {
                            if ["providers", "peers", "mcpServers", "permissions", "rules", "agentsSkills", "updateCheck", "updateChannel"].contains(&k.as_str()) {
                                continue;
                            }
                            cobj.insert(k, v);
                        }
                        if let Ok(merged) = serde_json::from_value::<BsConfig>(cur_val) {
                            cfg = merged;
                        }
                    }
                }
            }
        }
        cfg.project_file = Some(pf);
    }
    apply_env_overrides(&mut cfg);
    cfg
}

pub fn load_stored_keys() -> BTreeMap<String, String> {
    let p = paths();
    fs::read_to_string(&p.keys)
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default()
}

pub fn save_key(provider: &str, key: &str) -> Result<(), String> {
    let p = paths();
    let mut keys = load_stored_keys();
    keys.insert(provider.to_string(), key.trim().to_string());
    write_json_atomic(&p.keys, &keys, 0o600)
}

pub fn remove_key(provider: &str) -> Result<bool, String> {
    let p = paths();
    let mut keys = load_stored_keys();
    let had = keys.remove(provider).is_some();
    write_json_atomic(&p.keys, &keys, 0o600)?;
    Ok(had)
}

pub fn harness_refs() -> BTreeMap<String, String> {
    let mut out = BTreeMap::new();
    let Some(dir) = harness_dir() else {
        return out;
    };
    let cred = dir.join(".credentials.yaml");
    let Ok(text) = fs::read_to_string(&cred) else {
        return out;
    };
    if let Ok(Value::Object(root)) = serde_yaml::from_str::<Value>(&text) {
        if let Some(Value::Object(refs)) = root.get("refs") {
            for (k, v) in refs {
                if let Some(s) = v.as_str() {
                    if !s.trim().is_empty() {
                        out.insert(k.clone(), s.trim().to_string());
                    }
                }
            }
        }
    }
    out
}

pub fn key_env_for(provider: &str, cfg: Option<&BsConfig>) -> Vec<String> {
    if provider == "openrouter" {
        return vec!["BS_OPENROUTER_API_KEY".into(), "OPENROUTER_API_KEY".into()];
    }
    let mut names = vec![bs_key_env(provider)];
    if let Some(c) = cfg {
        if let Some(pc) = c.providers.get(provider) {
            if let Some(ke) = &pc.key_env {
                if !ke.is_empty() && !names.contains(ke) {
                    names.push(ke.clone());
                }
            }
            if let Some(pn) = &pc.preset {
                if let Some(pr) = preset(pn) {
                    if !pr.env_key.is_empty() && !names.contains(&pr.env_key.to_string()) {
                        names.push(pr.env_key.to_string());
                    }
                }
            }
        }
    }
    if let Some(pr) = preset(provider) {
        if !pr.env_key.is_empty() && !names.contains(&pr.env_key.to_string()) {
            names.push(pr.env_key.to_string());
        }
    }
    names
}

pub fn get_key(provider: &str, cfg: &BsConfig) -> Option<String> {
    if provider == "openrouter" {
        if let Some(k) = load_stored_keys().get("openrouter").filter(|s| !s.trim().is_empty()) {
            return Some(k.trim().to_string());
        }
        if let Ok(v) = env::var("BS_OPENROUTER_API_KEY") {
            if !v.trim().is_empty() {
                return Some(v.trim().to_string());
            }
        }
        if let Ok(v) = env::var("OPENROUTER_API_KEY") {
            if !v.trim().is_empty() {
                return Some(v.trim().to_string());
            }
        }
        return None;
    }
    if let Some(pc) = cfg.providers.get(provider) {
        if pc.no_key == Some(true) {
            return None;
        }
    }
    if let Some(k) = load_stored_keys().get(provider).filter(|s| !s.trim().is_empty()) {
        return Some(k.trim().to_string());
    }
    let refs = harness_refs();
    for env_name in key_env_for(provider, Some(cfg)) {
        if let Ok(v) = env::var(&env_name) {
            if !v.trim().is_empty() {
                return Some(v.trim().to_string());
            }
        }
        if let Some(v) = refs.get(&env_name) {
            return Some(v.clone());
        }
    }
    None
}

pub fn all_keys(cfg: &BsConfig) -> BTreeMap<String, String> {
    let mut out = BTreeMap::new();
    let mut providers: BTreeSet<String> = cfg.providers.keys().cloned().collect();
    providers.insert("openrouter".to_string());
    for p in providers {
        if let Some(k) = get_key(&p, cfg) {
            out.insert(p, k);
        }
    }
    out
}

pub fn provider_needs_key(provider: &str, cfg: &BsConfig) -> bool {
    if provider == "openrouter" {
        return true;
    }
    let Some(pc) = cfg.providers.get(provider) else {
        return true;
    };
    pc.no_key != Some(true)
}

pub fn redact(text: &str, secrets: &[String]) -> String {
    let mut out = text.to_string();
    for s in secrets {
        if s.len() >= 6 {
            out = out.replace(s, "[redacted]");
        }
    }
    out
}

pub fn settings_view(cfg: &BsConfig) -> Value {
    let mut v = serde_json::to_value(cfg).unwrap_or(Value::Null);
    if let Some(provs) = v.get_mut("providers").and_then(|x| x.as_object_mut()) {
        for (_name, pv) in provs.iter_mut() {
            if let Some(hdrs) = pv.get_mut("headers").and_then(|x| x.as_object_mut()) {
                for (_hk, hv) in hdrs.iter_mut() {
                    *hv = Value::String("••••".to_string());
                }
            }
        }
    }
    v
}

#[derive(Clone, Copy, Debug)]
pub struct SettingMeta {
    pub key: &'static str,
    pub aliases: &'static [&'static str],
    pub help: &'static str,
    pub project: bool,
}

pub const SETTINGS: &[SettingMeta] = &[
    SettingMeta { key: "default_model", aliases: &["model"], help: "model id", project: false },
    SettingMeta { key: "permission_mode", aliases: &["mode", "default_permission_mode"], help: "plan | default (ask) | auto | dont-ask | always-approve", project: false },
    SettingMeta { key: "reasoning_effort", aliases: &["effort", "model_reasoning_effort"], help: "default | off | minimal | low | medium | high | xhigh | max", project: false },
    SettingMeta { key: "sandbox", aliases: &["sandbox_mode"], help: "'' (follow mode) | workspace | read-only | strict | off", project: false },
    SettingMeta { key: "tool_network", aliases: &["toolNetwork", "network_access"], help: "network for shell commands (default false)", project: false },
    SettingMeta { key: "web_search", aliases: &["webTools", "web_tools"], help: "web_search + web_fetch via OpenRouter", project: false },
    SettingMeta { key: "web_model", aliases: &["webModel"], help: "OpenRouter model for web tools", project: false },
    SettingMeta { key: "auto_update", aliases: &["updateCheck", "check_for_updates"], help: "daily update notice (default true)", project: false },
    SettingMeta { key: "update_channel", aliases: &["updateChannel"], help: "stable | beta", project: false },
    SettingMeta { key: "show_thinking_blocks", aliases: &["showThinking", "thinking"], help: "show thinking blocks in TUI", project: false },
    SettingMeta { key: "remember_tool_approvals", aliases: &["rememberToolApprovals"], help: "offer always allow on approvals", project: false },
    SettingMeta { key: "plan_mode", aliases: &["planMode"], help: "plan mode enabled", project: false },
    SettingMeta { key: "show_tips", aliases: &["showTips"], help: "show welcome tips", project: false },
    SettingMeta { key: "default_selected_permission", aliases: &["defaultSelectedPermission"], help: "allow | deny", project: false },
    SettingMeta { key: "approval_key_window_ms", aliases: &["approvalKeyWindowMs"], help: "single-key approval window in ms (default 250)", project: false },
    SettingMeta { key: "rules", aliases: &["append_system_prompt", "instructions"], help: "extra system-prompt instructions", project: false },
    SettingMeta { key: "provider", aliases: &[], help: "active provider name", project: false },
    SettingMeta { key: "vision_model", aliases: &["visionModel"], help: "fallback vision model (provider:model)", project: true },
    SettingMeta { key: "fallback_models", aliases: &["fallbackModels", "fallback"], help: "comma-separated fallback targets, none, or default", project: true },
    SettingMeta { key: "model_variant", aliases: &["modelVariant", "variant"], help: "nitro | floor | exacto | off", project: true },
    SettingMeta { key: "subagent_model", aliases: &["subagentModel", "subagents"], help: "inherit | <model> | options", project: true },
    SettingMeta { key: "subagent_effort", aliases: &["subagentEffort"], help: "inherit | off..max | options", project: true },
    SettingMeta { key: "openrouter_models", aliases: &["openrouterModels"], help: "extra OpenRouter models", project: false },
    SettingMeta { key: "max_steps", aliases: &["maxSteps", "max_turns"], help: "max tool calls per turn (0 = unlimited)", project: false },
    SettingMeta { key: "max_repeat_tool_calls", aliases: &["maxRepeatToolCalls"], help: "loop guard threshold (0 = off)", project: false },
    SettingMeta { key: "max_subagents", aliases: &["maxSubagents"], help: "max concurrent subagents (default 40)", project: false },
    SettingMeta { key: "max_agents", aliases: &["maxAgents", "max_concurrent_agents"], help: "max concurrent live agents (0 = off, 1 = solo)", project: true },
    SettingMeta { key: "kv_cache_ttl", aliases: &["kvCacheTtl"], help: "KV-cache expiry hours (default 24, 0 = keep)", project: false },
    SettingMeta { key: "compact_threshold", aliases: &["compactThreshold"], help: "auto-compact context percent (0 = default 80)", project: false },
    SettingMeta { key: "auto_continue", aliases: &["autoContinue", "max_auto_continue"], help: "auto-continue count on cutoff (default 5)", project: false },
    SettingMeta { key: "harness_mode", aliases: &["harnessMode"], help: "ptc | standard", project: false },
    SettingMeta { key: "team", aliases: &["agentTeam", "agent_team"], help: "agent teamwork on/off", project: false },
    SettingMeta { key: "agents_skills", aliases: &["agentsSkills"], help: "load ~/.agents/skills", project: false },
];

pub fn find_setting(key: &str) -> Option<&'static SettingMeta> {
    let k = key.trim();
    let norm = k.to_ascii_lowercase().replace('-', "_");
    SETTINGS
        .iter()
        .find(|s| s.key == k || s.aliases.contains(&k))
        .or_else(|| SETTINGS.iter().find(|s| s.key == norm))
}

fn parse_bool_strict(s: &str) -> Result<bool, String> {
    match s.trim().to_ascii_lowercase().as_str() {
        "1" | "true" | "yes" | "on" => Ok(true),
        "0" | "false" | "no" | "off" => Ok(false),
        _ => Err("expected true or false".to_string()),
    }
}

pub fn apply_setting(cfg: &mut BsConfig, key: &str, raw_val: &str) -> Result<&'static SettingMeta, String> {
    let meta = find_setting(key).ok_or_else(|| {
        let names: Vec<&str> = SETTINGS.iter().map(|s| s.key).collect();
        format!("unknown setting {key}; known: {}", names.join(", "))
    })?;
    let v = raw_val.trim();
    match meta.key {
        "default_model" => {
            if let Some((p, m)) = v.split_once(':') {
                if !p.is_empty() && (p == "openrouter" || cfg.providers.contains_key(p)) {
                    if m.is_empty() {
                        return Err(format!("{v}: no model id after the provider"));
                    }
                    cfg.provider = p.to_string();
                    cfg.model = m.to_string();
                } else {
                    cfg.model = v.to_string();
                }
            } else {
                cfg.model = v.to_string();
            }
        }
        "provider" => cfg.provider = v.to_string(),
        "permission_mode" => {
            cfg.mode = resolve_mode_id(v)
                .ok_or_else(|| format!("unknown permission mode {v} ({})", meta.help))?
                .to_string();
        }
        "reasoning_effort" => {
            let e = resolve_effort(v);
            if !e.is_empty() && !REASONING_EFFORTS.contains(&e.as_str()) {
                return Err(format!("unknown reasoning effort {v} (default | {})", REASONING_EFFORTS.join(" | ")));
            }
            cfg.effort = e;
        }
        "sandbox" => {
            if v.eq_ignore_ascii_case("observe") {
                return Err("sandbox observe is not supported".to_string());
            }
            if v.is_empty() || v.eq_ignore_ascii_case("default") || v.eq_ignore_ascii_case("enforce") {
                cfg.sandbox.clear();
            } else {
                cfg.sandbox = resolve_sandbox(v)
                    .ok_or_else(|| format!("unknown sandbox {v}"))?
                    .to_string();
            }
        }
        "tool_network" => cfg.tool_network = parse_bool_strict(v)?,
        "web_search" => cfg.web_tools = Some(parse_bool_strict(v)?),
        "web_model" => cfg.web_model = v.to_string(),
        "auto_update" => cfg.update_check = parse_bool_strict(v)?,
        "update_channel" => {
            if v != "stable" && v != "beta" {
                return Err("update_channel must be stable or beta".to_string());
            }
            cfg.update_channel = v.to_string();
        }
        "show_thinking_blocks" => cfg.show_thinking = parse_bool_strict(v)?,
        "remember_tool_approvals" => cfg.remember_tool_approvals = parse_bool_strict(v)?,
        "plan_mode" => cfg.plan_mode = parse_bool_strict(v)?,
        "show_tips" => cfg.show_tips = parse_bool_strict(v)?,
        "default_selected_permission" => {
            let l = v.to_ascii_lowercase();
            if l != "allow" && l != "deny" {
                return Err("default_selected_permission takes allow or deny".to_string());
            }
            cfg.default_selected_permission = l;
        }
        "approval_key_window_ms" => {
            cfg.approval_key_window_ms = v.parse::<u64>().map_err(|_| "expected integer".to_string())?;
        }
        "rules" => cfg.rules = v.to_string(),
        "vision_model" => {
            let l = v.to_ascii_lowercase();
            cfg.vision_model = if l.is_empty() || l == "none" || l == "off" {
                None
            } else {
                Some(v.to_string())
            };
        }
        "fallback_models" => {
            let l = v.to_ascii_lowercase();
            if l == "none" || l == "off" || l == "[]" {
                cfg.fallback_models = Some(Vec::new());
            } else if l == "default" {
                cfg.fallback_models = None;
            } else {
                cfg.fallback_models = Some(
                    v.split(',')
                        .map(|x| x.trim().to_string())
                        .filter(|x| !x.is_empty())
                        .collect(),
                );
            }
        }
        "model_variant" => {
            let l = v.to_ascii_lowercase();
            if l == "off" || l == "none" || l.is_empty() {
                cfg.model_variant.clear();
            } else if ROUTING_VARIANTS.contains(&l.as_str()) {
                cfg.model_variant = l;
            } else {
                return Err(format!("unknown variant {v} (nitro | floor | exacto | off)"));
            }
        }
        "subagent_model" => {
            if v == "inherit" || v == "same" {
                cfg.subagent_model.mode = "inherit".to_string();
                cfg.subagent_model.model = None;
            } else if v == "options" {
                cfg.subagent_model.mode = "options".to_string();
            } else {
                cfg.subagent_model.mode = "fixed".to_string();
                cfg.subagent_model.model = Some(v.to_string());
            }
        }
        "subagent_effort" => {
            if v == "inherit" || v == "same" {
                cfg.subagent_effort.mode = "inherit".to_string();
                cfg.subagent_effort.effort = None;
            } else if v == "options" {
                cfg.subagent_effort.mode = "options".to_string();
            } else {
                cfg.subagent_effort.mode = "fixed".to_string();
                cfg.subagent_effort.effort = Some(resolve_effort(v));
            }
        }
        "openrouter_models" => {
            cfg.openrouter_models = v
                .split(',')
                .map(|x| x.trim().to_string())
                .filter(|x| !x.is_empty())
                .collect();
        }
        "max_steps" => cfg.max_steps = v.parse().map_err(|_| "expected integer".to_string())?,
        "max_repeat_tool_calls" => cfg.max_repeat_tool_calls = v.parse().map_err(|_| "expected integer".to_string())?,
        "max_subagents" => cfg.max_subagents = v.parse().map_err(|_| "expected integer".to_string())?,
        "max_agents" => cfg.max_agents = v.parse().map_err(|_| "expected integer".to_string())?,
        "kv_cache_ttl" => cfg.kv_cache_ttl = v.parse().map_err(|_| "expected integer".to_string())?,
        "compact_threshold" => cfg.compact_threshold = v.parse().map_err(|_| "expected integer".to_string())?,
        "auto_continue" => cfg.auto_continue = Some(v.parse().map_err(|_| "expected integer".to_string())?),
        "harness_mode" => {
            if v != "ptc" && v != "standard" {
                return Err("harness_mode must be ptc or standard".to_string());
            }
            cfg.harness_mode = v.to_string();
        }
        "team" => cfg.team = parse_bool_strict(v)?,
        "agents_skills" => cfg.agents_skills = parse_bool_strict(v)?,
        _ => {}
    }
    Ok(meta)
}

pub fn unset_setting(cfg: &mut BsConfig, key: &str) -> Result<&'static SettingMeta, String> {
    let meta = find_setting(key).ok_or_else(|| format!("unknown setting {key}"))?;
    let def = BsConfig::default();
    match meta.key {
        "default_model" => cfg.model = def.model,
        "permission_mode" => cfg.mode = def.mode,
        "reasoning_effort" => cfg.effort = def.effort,
        "sandbox" => cfg.sandbox = def.sandbox,
        "tool_network" => cfg.tool_network = def.tool_network,
        "web_search" => cfg.web_tools = None,
        "web_model" => cfg.web_model = def.web_model,
        "auto_update" => cfg.update_check = def.update_check,
        "update_channel" => cfg.update_channel = def.update_channel,
        "show_thinking_blocks" => cfg.show_thinking = def.show_thinking,
        "remember_tool_approvals" => cfg.remember_tool_approvals = def.remember_tool_approvals,
        "plan_mode" => cfg.plan_mode = def.plan_mode,
        "show_tips" => cfg.show_tips = def.show_tips,
        "default_selected_permission" => cfg.default_selected_permission = def.default_selected_permission,
        "approval_key_window_ms" => cfg.approval_key_window_ms = def.approval_key_window_ms,
        "rules" => cfg.rules = def.rules,
        "provider" => cfg.provider = def.provider,
        "vision_model" => cfg.vision_model = None,
        "fallback_models" => cfg.fallback_models = None,
        "model_variant" => cfg.model_variant = def.model_variant,
        "subagent_model" => cfg.subagent_model = def.subagent_model,
        "subagent_effort" => cfg.subagent_effort = def.subagent_effort,
        "openrouter_models" => cfg.openrouter_models = def.openrouter_models,
        "max_steps" => cfg.max_steps = def.max_steps,
        "max_repeat_tool_calls" => cfg.max_repeat_tool_calls = def.max_repeat_tool_calls,
        "max_subagents" => cfg.max_subagents = def.max_subagents,
        "max_agents" => cfg.max_agents = def.max_agents,
        "kv_cache_ttl" => cfg.kv_cache_ttl = def.kv_cache_ttl,
        "compact_threshold" => cfg.compact_threshold = def.compact_threshold,
        "auto_continue" => cfg.auto_continue = def.auto_continue,
        "harness_mode" => cfg.harness_mode = def.harness_mode,
        "team" => cfg.team = def.team,
        "agents_skills" => cfg.agents_skills = def.agents_skills,
        _ => {}
    }
    Ok(meta)
}

pub fn setting_value(cfg: &BsConfig, key: &str) -> Result<Value, String> {
    let meta = find_setting(key).ok_or_else(|| format!("unknown setting {key}"))?;
    let v = match meta.key {
        "default_model" => Value::String(cfg.model.clone()),
        "permission_mode" => Value::String(cfg.mode.clone()),
        "reasoning_effort" => Value::String(cfg.effort.clone()),
        "sandbox" => Value::String(cfg.sandbox.clone()),
        "tool_network" => Value::Bool(cfg.tool_network),
        "web_search" => cfg.web_tools.map(Value::Bool).unwrap_or(Value::Null),
        "web_model" => Value::String(cfg.web_model.clone()),
        "auto_update" => Value::Bool(cfg.update_check),
        "update_channel" => Value::String(cfg.update_channel.clone()),
        "show_thinking_blocks" => Value::Bool(cfg.show_thinking),
        "remember_tool_approvals" => Value::Bool(cfg.remember_tool_approvals),
        "plan_mode" => Value::Bool(cfg.plan_mode),
        "show_tips" => Value::Bool(cfg.show_tips),
        "default_selected_permission" => Value::String(cfg.default_selected_permission.clone()),
        "approval_key_window_ms" => Value::from(cfg.approval_key_window_ms),
        "rules" => Value::String(cfg.rules.clone()),
        "provider" => Value::String(cfg.provider.clone()),
        "vision_model" => cfg.vision_model.clone().map(Value::String).unwrap_or(Value::Null),
        "fallback_models" => cfg
            .fallback_models
            .as_ref()
            .map(|l| serde_json::to_value(l).unwrap_or(Value::Null))
            .unwrap_or(Value::Null),
        "model_variant" => Value::String(cfg.model_variant.clone()),
        "subagent_model" => serde_json::to_value(&cfg.subagent_model).unwrap_or(Value::Null),
        "subagent_effort" => serde_json::to_value(&cfg.subagent_effort).unwrap_or(Value::Null),
        "openrouter_models" => serde_json::to_value(&cfg.openrouter_models).unwrap_or(Value::Null),
        "max_steps" => Value::from(cfg.max_steps),
        "max_repeat_tool_calls" => Value::from(cfg.max_repeat_tool_calls),
        "max_subagents" => Value::from(cfg.max_subagents),
        "max_agents" => Value::from(cfg.max_agents),
        "kv_cache_ttl" => Value::from(cfg.kv_cache_ttl),
        "compact_threshold" => Value::from(cfg.compact_threshold),
        "auto_continue" => cfg.auto_continue.map(Value::from).unwrap_or(Value::Null),
        "harness_mode" => Value::String(cfg.harness_mode.clone()),
        "team" => Value::Bool(cfg.team),
        "agents_skills" => Value::Bool(cfg.agents_skills),
        _ => Value::Null,
    };
    Ok(v)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn settings_and_header_masking() {
        let mut cfg = BsConfig::default();
        apply_setting(&mut cfg, "harness_mode", "standard").unwrap();
        assert_eq!(cfg.harness_mode, "standard");
        apply_setting(&mut cfg, "max_agents", "1").unwrap();
        assert_eq!(cfg.max_agents, 1);

        let mut hdrs = BTreeMap::new();
        hdrs.insert("Authorization".into(), "Bearer super-secret-key".into());
        cfg.providers.insert(
            "custom".into(),
            ProviderConfig {
                base_url: "https://api.example.com/v1".into(),
                models: vec!["m1".into()],
                headers: Some(hdrs),
                ..Default::default()
            },
        );
        let view = settings_view(&cfg);
        assert_eq!(
            view["providers"]["custom"]["headers"]["Authorization"],
            Value::String("••••".to_string())
        );
        assert_eq!(redact("token=sk-1234567890", &["sk-1234567890".into()]), "token=[redacted]");
    }
}
