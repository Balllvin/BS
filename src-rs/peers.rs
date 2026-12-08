use crate::config::{
    BsConfig, PeerConfig, ProviderConfig, SshTunnelConfig, all_keys, load_config, paths, save_config,
    save_key, write_atomic, write_json_atomic,
};
use crate::llm::{http_get_bytes_with, http_post_json_with, pinned_client};
use crate::peerd::{LiveServerInfo, PeerClientCred, load_token_store, save_token_store};
use crate::sessions::{
    custom_titles, is_temp_project_key, project_key, read_header_fast, reanchor_session_cwd,
    rename_session, rewrite_session_header_cwd, sessions_root,
};
use base64::Engine;
use http::Method;
use http_body_util::{BodyExt, Full};
use bytes::Bytes;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::net::TcpListener;
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

pub fn valid_peer_name(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 32
        && !s.starts_with('-')
        && s.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_' || c == '.')
}

pub fn valid_ssh_host(s: &str) -> bool {
    !s.is_empty()
        && s.len() <= 128
        && !s.starts_with('-')
        && !s.chars().any(|c| c.is_whitespace() || c.is_control() || matches!(c, ';' | '&' | '|' | '`' | '$'))
}

pub fn ssh_target_order<'a>(name: &'a str, peers: &'a BTreeMap<String, PeerConfig>) -> Vec<&'a str> {
    let mut out = Vec::new();
    if let Some(p) = peers.get(name) {
        if !p.ssh.is_empty() {
            out.push(p.ssh.as_str());
        }
        if let Some(fb) = &p.fallback_ssh {
            if !fb.is_empty() && !out.contains(&fb.as_str()) {
                out.push(fb.as_str());
            }
        }
    } else if valid_ssh_host(name) {
        out.push(name);
    }
    out
}

pub fn ssh_control_args() -> Vec<String> {
    let sock_dir = paths().cache.join("ssh");
    let _ = fs::create_dir_all(&sock_dir);
    let _ = fs::set_permissions(&sock_dir, fs::Permissions::from_mode(0o700));
    vec![
        "-o".into(),
        "BatchMode=yes".into(),
        "-o".into(),
        "ControlMaster=auto".into(),
        "-o".into(),
        "ControlPersist=10m".into(),
        "-o".into(),
        format!("ControlPath={}/cm-%C", sock_dir.display()),
        "-o".into(),
        "ConnectTimeout=5".into(),
    ]
}

pub async fn run_ssh(targets: &[&str], remote_cmd: &str, stdin_data: Option<&[u8]>, timeout_ms: u64) -> Result<(String, Vec<u8>), String> {
    if targets.is_empty() {
        return Err("no SSH target".to_string());
    }
    let mut last_err = String::new();
    for target in targets {
        if !valid_ssh_host(target) {
            continue;
        }
        let mut cmd = tokio::process::Command::new("ssh");
        for a in ssh_control_args() {
            cmd.arg(a);
        }
        cmd.arg("--").arg(*target).arg(remote_cmd);
        cmd.stdin(if stdin_data.is_some() { Stdio::piped() } else { Stdio::null() });
        cmd.stdout(Stdio::piped());
        cmd.stderr(Stdio::piped());

        let Ok(mut child) = cmd.spawn() else {
            last_err = format!("failed to spawn ssh for {target}");
            continue;
        };
        if let Some(data) = stdin_data {
            if let Some(mut stdin) = child.stdin.take() {
                use tokio::io::AsyncWriteExt;
                let _ = stdin.write_all(data).await;
                let _ = stdin.shutdown().await;
            }
        }
        let res = tokio::time::timeout(Duration::from_millis(timeout_ms), child.wait_with_output()).await;
        match res {
            Ok(Ok(out)) if out.status.success() => return Ok((target.to_string(), out.stdout)),
            Ok(Ok(out)) => {
                let err = String::from_utf8_lossy(&out.stderr).trim().to_string();
                last_err = if err.is_empty() { format!("exit {}", out.status) } else { err };
            }
            Ok(Err(e)) => last_err = e.to_string(),
            Err(_) => {
                last_err = format!("ssh {target} timed out after {timeout_ms}ms");
            }
        }
    }
    Err(if last_err.is_empty() { "unreachable".into() } else { last_err })
}

pub fn map_peer_path(raw: &str, from_home: &str, to_home: &str, path_map: Option<&BTreeMap<String, String>>) -> String {
    if raw.is_empty() {
        return String::new();
    }
    if let Some(pm) = path_map {
        let mut entries: Vec<(&String, &String)> = pm.iter().collect();
        entries.sort_by(|a, b| b.0.len().cmp(&a.0.len()));
        for (src, dst) in entries {
            let s = src.trim_end_matches('/');
            if raw == s || raw.starts_with(&format!("{s}/")) {
                return format!("{}{}", dst.trim_end_matches('/'), &raw[s.len()..]);
            }
        }
    }
    let fh = from_home.trim_end_matches('/');
    let th = to_home.trim_end_matches('/');
    if !fh.is_empty() && !th.is_empty() {
        if raw == fh || raw.starts_with(&format!("{fh}/")) {
            return format!("{th}{}", &raw[fh.len()..]);
        }
    }
    raw.to_string()
}

pub fn invert_path_map(pm: Option<&BTreeMap<String, String>>) -> Option<BTreeMap<String, String>> {
    pm.map(|m| m.iter().map(|(k, v)| (v.clone(), k.clone())).collect())
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PeerProbe {
    pub reachable: bool,
    pub target: String,
    pub transport: String,
    pub latency_ms: u64,
    #[serde(default)]
    pub os: String,
    #[serde(default)]
    pub arch: String,
    #[serde(default)]
    pub bscode_version: String,
    #[serde(default)]
    pub remote_home: String,
    #[serde(default)]
    pub live_servers: Vec<LiveServerInfo>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
}

fn find_peer_name_for_config<'a>(peer: &PeerConfig, cfg: &'a BsConfig) -> Option<&'a str> {
    cfg.peers.as_ref()?.iter().find_map(|(name, p)| {
        if p.ssh == peer.ssh { Some(name.as_str()) } else { None }
    })
}

pub fn resolve_peerd_cred(peer_name: Option<&str>, peer: &PeerConfig) -> Option<PeerClientCred> {
    let store = load_token_store();
    if let Some(name) = peer_name {
        if let Some(c) = store.peers.get(name) {
            if !c.url.is_empty() && !c.fingerprint.is_empty() && !c.token.is_empty() {
                return Some(c.clone());
            }
        }
    }
    if let (Some(url), Some(fp)) = (&peer.peerd_url, &peer.peerd_fingerprint) {
        if let Some(name) = peer_name {
            if let Some(c) = store.peers.get(name) {
                return Some(PeerClientCred {
                    url: url.clone(),
                    fingerprint: fp.clone(),
                    token: c.token.clone(),
                });
            }
        }
    }
    None
}

async fn probe_via_peerd(cred: &PeerClientCred) -> Result<PeerProbe, String> {
    let t0 = Instant::now();
    let client = pinned_client(&cred.fingerprint);
    let url = format!("{}/v1/status", cred.url.trim_end_matches('/'));
    let auth = format!("Bearer {}", cred.token);
    let (status, bytes) = http_get_bytes_with(&client, &url, &[("authorization", &auth)], 1500).await?;
    if !status.is_success() {
        return Err(format!("peerd HTTP {}", status.as_u16()));
    }
    let v: Value = serde_json::from_slice(&bytes).map_err(|e| e.to_string())?;
    let latency_ms = t0.elapsed().as_millis() as u64;
    let servers: Vec<LiveServerInfo> = serde_json::from_value(v.get("servers").cloned().unwrap_or(json!([])))
        .unwrap_or_default();
    Ok(PeerProbe {
        reachable: true,
        target: cred.url.clone(),
        transport: "peerd-tls".into(),
        latency_ms,
        os: v.get("os").and_then(|s| s.as_str()).unwrap_or("").into(),
        arch: v.get("arch").and_then(|s| s.as_str()).unwrap_or("").into(),
        bscode_version: format!("BS {}", v.get("version").and_then(|s| s.as_str()).unwrap_or("")),
        remote_home: v.get("home").and_then(|s| s.as_str()).unwrap_or("").into(),
        live_servers: servers,
        error: None,
    })
}

pub async fn probe_peer(peer_name: Option<&str>, peer: &PeerConfig) -> PeerProbe {
    if let Some(cred) = resolve_peerd_cred(peer_name, peer) {
        if let Ok(p) = probe_via_peerd(&cred).await {
            return p;
        }
    }
    let cfg = load_config();
    let targets = if let Some(n) = peer_name {
        cfg.peers
            .as_ref()
            .map(|ps| ssh_target_order(n, ps))
            .unwrap_or_else(|| vec![peer.ssh.as_str()])
    } else {
        let mut v = vec![peer.ssh.as_str()];
        if let Some(fb) = &peer.fallback_ssh {
            v.push(fb.as_str());
        }
        v
    };
    let t0 = Instant::now();
    let py = r#"python3 -c '
import json, os, platform, subprocess, urllib.parse, urllib.request
os.environ["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + os.environ.get("PATH", "")
home = os.path.expanduser("~")
ver = ""
for b in [os.path.expanduser("~/.local/bin/bscode"), "bscode"]:
  try:
    r = subprocess.run([b, "--version"], capture_output=True, text=True, timeout=3)
    if r.returncode == 0 and r.stdout.strip():
      ver = r.stdout.strip(); break
  except Exception: pass
ports = [8080, 11434, 1234, 8000]
try:
  cfg = json.load(open(os.path.expanduser("~/.bs/config.json")))
  for pc in (cfg.get("providers") or {}).values():
    if not isinstance(pc, dict) or pc.get("sshTunnel"): continue
    u = urllib.parse.urlparse(pc.get("baseURL") or "")
    if u.hostname in ("127.0.0.1", "localhost") and u.port and u.port not in ports:
      ports.append(u.port)
except Exception: pass
servers = []
for port in ports:
  try:
    req = urllib.request.Request(f"http://127.0.0.1:{port}/v1/models")
    with urllib.request.urlopen(req, timeout=0.4) as resp:
      data = json.loads(resp.read().decode("utf-8", "ignore"))
      models = [m["id"] for m in data.get("data", []) if isinstance(m, dict) and m.get("id")]
      if models: servers.append({"port": port, "models": models})
  except Exception: pass
print(json.dumps({"os": platform.system().lower(), "arch": platform.machine(), "version": ver, "home": home, "servers": servers}))
'"#;
    match run_ssh(&targets, py, None, 8000).await {
        Ok((target, stdout)) => {
            let latency_ms = t0.elapsed().as_millis() as u64;
            let v: Value = serde_json::from_slice(&stdout).unwrap_or(Value::Null);
            PeerProbe {
                reachable: true,
                target,
                transport: "ssh".into(),
                latency_ms,
                os: v.get("os").and_then(|s| s.as_str()).unwrap_or("").into(),
                arch: v.get("arch").and_then(|s| s.as_str()).unwrap_or("").into(),
                bscode_version: v.get("version").and_then(|s| s.as_str()).unwrap_or("").into(),
                remote_home: v.get("home").and_then(|s| s.as_str()).unwrap_or("").into(),
                live_servers: serde_json::from_value(v.get("servers").cloned().unwrap_or(json!([]))).unwrap_or_default(),
                error: None,
            }
        }
        Err(e) => PeerProbe {
            reachable: false,
            target: peer.ssh.clone(),
            transport: "ssh".into(),
            latency_ms: 0,
            os: String::new(),
            arch: String::new(),
            bscode_version: String::new(),
            remote_home: String::new(),
            live_servers: Vec::new(),
            error: Some(e),
        },
    }
}

pub fn resolve_ssh_host_ip(host_alias: &str) -> Option<String> {
    if !valid_ssh_host(host_alias) {
        return None;
    }
    let out = Command::new("ssh")
        .args(["-G", "--", host_alias])
        .output()
        .ok()?;
    if !out.status.success() {
        return None;
    }
    let text = String::from_utf8_lossy(&out.stdout);
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix("hostname ") {
            let ip = rest.trim();
            if !ip.is_empty() {
                return Some(ip.to_string());
            }
        }
    }
    None
}

pub async fn pair_peerd(peer_name: &str, peer: &PeerConfig, port: u16) -> Result<PeerClientCred, String> {
    let cfg = load_config();
    let targets = cfg
        .peers
        .as_ref()
        .map(|ps| ssh_target_order(peer_name, ps))
        .unwrap_or_else(|| vec![peer.ssh.as_str()]);

    let cmd = format!(
        "export PATH=/opt/homebrew/bin:/usr/local/bin:$HOME/.local/bin:$PATH; \"$(command -v bscode || echo \"$HOME/.local/bin/bscode\")\" peerd-cred --port {port}"
    );
    let (matched_host, stdout) = run_ssh(&targets, &cmd, None, 8000).await?;
    let v: Value = serde_json::from_slice(&stdout).map_err(|e| format!("bad peerd-cred output: {e}"))?;
    let token = v.get("token").and_then(|s| s.as_str()).ok_or("missing token")?.to_string();
    let fp = v.get("fingerprint").and_then(|s| s.as_str()).ok_or("missing fingerprint")?.to_string();
    let host_ip = resolve_ssh_host_ip(&matched_host).unwrap_or(matched_host);
    let url = format!("https://{host_ip}:{port}");

    let cred = PeerClientCred {
        token: token.clone(),
        fingerprint: fp.clone(),
        url: url.clone(),
    };
    let probe_res = probe_via_peerd(&cred).await;
    let mut store = load_token_store();
    store.peers.insert(peer_name.to_string(), cred.clone());
    save_token_store(&store)?;

    let mut cfg = load_config();
    if let Some(p) = cfg.peers.as_mut().and_then(|m| m.get_mut(peer_name)) {
        p.peerd_url = Some(url.clone());
        p.peerd_fingerprint = Some(fp.clone());
        let _ = save_config(&cfg);
    }

    if let Err(e) = probe_res {
        return Err(format!("paired credentials from SSH but direct TLS {url} failed ({e}); SSH fallback stays active"));
    }
    Ok(cred)
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncSessionItem {
    pub id: String,
    pub proj: String,
    pub file_name: String,
    pub file_rel: String,
    pub cwd: String,
    pub mtime_ms: u64,
    pub size: u64,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncBaseline {
    pub local_mtime_ms: u64,
    pub local_size: u64,
    pub remote_mtime_ms: u64,
    pub remote_size: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct SyncAction {
    pub id: String,
    pub action: String,
    pub reason: String,
    pub cwd: Option<String>,
    #[serde(skip)]
    pub local: Option<SyncSessionItem>,
    #[serde(skip)]
    pub remote: Option<SyncSessionItem>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct SyncSummary {
    pub peer: String,
    pub pulled: usize,
    pub pushed: usize,
    pub skipped: usize,
    pub conflicts: usize,
    pub titles_merged: usize,
    pub dry_run: bool,
    pub transport: String,
    pub elapsed_ms: u64,
    pub actions: Vec<SyncAction>,
}

pub fn is_safe_session_segment(s: &str) -> bool {
    !s.is_empty() && !s.starts_with('.') && !s.contains('/') && !s.contains('\\') && !s.contains('\0') && !s.contains('\r') && !s.contains('\n')
}

pub fn plan_session_sync(
    local_items: &[SyncSessionItem],
    remote_items: &[SyncSessionItem],
    prev_state: &BTreeMap<String, SyncBaseline>,
    direction: &str,
) -> Vec<SyncAction> {
    let by_local: BTreeMap<&str, &SyncSessionItem> = local_items.iter().map(|x| (x.id.as_str(), x)).collect();
    let by_remote: BTreeMap<&str, &SyncSessionItem> = remote_items.iter().map(|x| (x.id.as_str(), x)).collect();
    let mut ids: BTreeSet<&str> = BTreeSet::new();
    ids.extend(by_local.keys().copied());
    ids.extend(by_remote.keys().copied());

    let mut out = Vec::new();
    for id in ids {
        let loc = by_local.get(id).copied();
        let rem = by_remote.get(id).copied();
        let prev = prev_state.get(id);

        match (loc, rem) {
            (Some(l), None) => {
                let (action, reason) = if direction == "pull" { ("skip", "pull-only") } else { ("push", "new-local") };
                out.push(SyncAction { id: id.into(), action: action.into(), reason: reason.into(), cwd: Some(l.cwd.clone()), local: Some(l.clone()), remote: None });
            }
            (None, Some(r)) => {
                let (action, reason) = if direction == "push" { ("skip", "push-only") } else { ("pull", "new-remote") };
                out.push(SyncAction { id: id.into(), action: action.into(), reason: reason.into(), cwd: Some(r.cwd.clone()), local: None, remote: Some(r.clone()) });
            }
            (Some(l), Some(r)) => {
                let loc_changed = prev.is_none_or(|p| l.mtime_ms.abs_diff(p.local_mtime_ms) > 1000 || l.size != p.local_size);
                let rem_changed = prev.is_none_or(|p| r.mtime_ms.abs_diff(p.remote_mtime_ms) > 1000 || r.size != p.remote_size);
                if !loc_changed && !rem_changed {
                    out.push(SyncAction { id: id.into(), action: "skip".into(), reason: "in-sync".into(), cwd: Some(l.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                } else if loc_changed && !rem_changed {
                    let action = if direction == "pull" { "skip" } else { "push" };
                    out.push(SyncAction { id: id.into(), action: action.into(), reason: "local-newer".into(), cwd: Some(l.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                } else if rem_changed && !loc_changed {
                    let action = if direction == "push" { "skip" } else { "pull" };
                    out.push(SyncAction { id: id.into(), action: action.into(), reason: "remote-newer".into(), cwd: Some(r.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                } else if prev.is_none() && r.mtime_ms.abs_diff(l.mtime_ms) <= 2000 {
                    out.push(SyncAction { id: id.into(), action: "skip".into(), reason: "matched-mtime".into(), cwd: Some(l.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                } else if r.mtime_ms > l.mtime_ms {
                    let action = if direction == "push" { "skip" } else { "pull" };
                    out.push(SyncAction { id: id.into(), action: action.into(), reason: "conflict-remote-newer".into(), cwd: Some(r.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                } else {
                    let action = if direction == "pull" { "skip" } else { "push" };
                    out.push(SyncAction { id: id.into(), action: action.into(), reason: "conflict-local-newer".into(), cwd: Some(l.cwd.clone()), local: Some(l.clone()), remote: Some(r.clone()) });
                }
            }
            (None, None) => {}
        }
    }
    out
}

pub fn scan_local_sessions(
    include_tmp: bool,
    since_ms: u64,
    limit: usize,
    session_id: Option<&str>,
    cwd_filter: Option<&Path>,
) -> Vec<SyncSessionItem> {
    let root = sessions_root();
    if !root.is_dir() {
        return Vec::new();
    }
    let target_proj = cwd_filter.map(|c| project_key(&c.to_string_lossy()));
    let mut items = Vec::new();
    let Ok(projs) = fs::read_dir(&root) else { return items };
    for pe in projs.flatten() {
        let proj = pe.file_name().to_string_lossy().to_string();
        if proj.starts_with('.') { continue; }
        if let Some(ref tp) = target_proj {
            if &proj != tp { continue; }
        }
        if !include_tmp && is_temp_project_key(&proj) { continue; }
        let Ok(sids) = fs::read_dir(pe.path()) else { continue };
        for se in sids.flatten() {
            let id = se.file_name().to_string_lossy().to_string();
            if id.starts_with('.') { continue; }
            if let Some(q) = session_id {
                if id != q && !id.starts_with(q) { continue; }
            }
            let sdir = se.path();
            if !sdir.is_dir() { continue; }
            let Ok(files) = fs::read_dir(&sdir) else { continue };
            let mut best: Option<(u32, String, PathBuf)> = None;
            for fe in files.flatten() {
                let fn_str = fe.file_name().to_string_lossy().to_string();
                let ver = if fn_str == "session.jsonl" || fn_str == "session.jsonl.zstd" { Some(0) } else if let Some(rest) = fn_str.strip_prefix("session.v") { rest.split('.').next().and_then(|n| n.parse().ok()) } else { None };
                if let Some(v) = ver {
                    if best.as_ref().is_none_or(|b| v > b.0) {
                        best = Some((v, fn_str, fe.path()));
                    }
                }
            }
            let Some((_, fname, full)) = best else { continue };
            let Ok(meta) = fs::metadata(&full) else { continue };
            let mtime_ms = meta.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_millis() as u64).unwrap_or(0);
            if since_ms > 0 && mtime_ms < since_ms { continue; }
            let Some(h) = read_header_fast(&full) else { continue };
            if h.get("origin").and_then(|s| s.as_str()) == Some("subagent") || h.get("parentSession").is_some() { continue; }
            let cwd = h.get("cwd").and_then(|s| s.as_str()).unwrap_or("").to_string();
            if let Some(cf) = cwd_filter {
                if cwd.is_empty() || Path::new(&cwd) != cf { continue; }
            }
            items.push(SyncSessionItem {
                id,
                proj: proj.clone(),
                file_name: fname.clone(),
                file_rel: format!("{proj}/{}/{fname}", se.file_name().to_string_lossy()),
                cwd,
                mtime_ms,
                size: meta.len(),
            });
        }
    }
    items.sort_by(|a, b| b.mtime_ms.cmp(&a.mtime_ms));
    if limit > 0 && items.len() > limit {
        items.truncate(limit);
    }
    items
}

pub struct SyncOptions<'a> {
    pub direction: &'a str,
    pub cwd: Option<&'a Path>,
    pub all: bool,
    pub since_days: u64,
    pub include_tmp: bool,
    pub dry_run: bool,
    pub session_id: Option<&'a str>,
    pub timeout_ms: u64,
}

impl Default for SyncOptions<'_> {
    fn default() -> Self {
        Self {
            direction: "both",
            cwd: None,
            all: false,
            since_days: 30,
            include_tmp: false,
            dry_run: false,
            session_id: None,
            timeout_ms: 20_000,
        }
    }
}

fn load_sync_state() -> BTreeMap<String, BTreeMap<String, SyncBaseline>> {
    fs::read_to_string(paths().peer_sync_state)
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default()
}

fn save_sync_state(store: &BTreeMap<String, BTreeMap<String, SyncBaseline>>) {
    let _ = write_json_atomic(&paths().peer_sync_state, store, 0o600);
}

fn set_mtime(file: &Path, mtime_ms: u64) {
    if mtime_ms == 0 { return; }
    let secs = (mtime_ms / 1000) as libc::time_t;
    let nsecs = ((mtime_ms % 1000) * 1_000_000) as libc::c_long;
    let ts = [libc::timespec { tv_sec: secs, tv_nsec: nsecs }, libc::timespec { tv_sec: secs, tv_nsec: nsecs }];
    if let Ok(c) = std::ffi::CString::new(file.to_string_lossy().as_bytes()) {
        unsafe { libc::utimensat(libc::AT_FDCWD, c.as_ptr(), ts.as_ptr(), 0); }
    }
}

pub async fn sync_sessions_with_peer(peer_name: &str, peer: &PeerConfig, opts: SyncOptions<'_>) -> Result<SyncSummary, String> {
    let t0 = Instant::now();
    let local_home = dirs::home_dir().map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
    let now_ms = SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_millis() as u64).unwrap_or(0);
    let since_ms = if opts.all { 0 } else { now_ms.saturating_sub(opts.since_days * 86_400_000) };
    let limit = if opts.all { 0 } else { 250 };
    let inv_pm = invert_path_map(peer.path_map.as_ref());
    let remote_cwd_filter = opts.cwd.zip(peer.remote_home.as_deref()).map(|(lc, rh)| {
        map_peer_path(&lc.to_string_lossy(), &local_home, rh, inv_pm.as_ref())
    });
    let remote_proj_filter = remote_cwd_filter.as_deref().map(project_key).unwrap_or_default();

    let inv_req = json!({
        "sinceMs": since_ms,
        "limit": limit,
        "includeTmp": opts.include_tmp,
        "sessionId": opts.session_id.unwrap_or(""),
        "remoteCwd": remote_cwd_filter.clone().unwrap_or_default(),
        "remoteProj": remote_proj_filter,
    });

    let cfg = load_config();
    let targets = cfg.peers.as_ref().map(|ps| ssh_target_order(peer_name, ps)).unwrap_or_else(|| vec![peer.ssh.as_str()]);
    let cred = resolve_peerd_cred(Some(peer_name), peer);
    let mut use_peerd = false;
    let inv_json: Value = if let Some(ref c) = cred {
        let client = pinned_client(&c.fingerprint);
        let auth = format!("Bearer {}", c.token);
        let url = format!("{}/v1/sessions/inventory", c.url.trim_end_matches('/'));
        match http_post_json_with(&client, &url, &[("authorization", &auth)], &inv_req, 5000).await {
            Ok((st, val)) if st.is_success() => {
                use_peerd = true;
                val
            }
            _ => ssh_inventory(&targets, &inv_req, opts.timeout_ms).await?,
        }
    } else {
        ssh_inventory(&targets, &inv_req, opts.timeout_ms).await?
    };

    let remote_home = inv_json.get("home").and_then(|s| s.as_str()).filter(|s| !s.is_empty()).map(str::to_string).or_else(|| peer.remote_home.clone()).unwrap_or_default();
    let raw_items: Vec<SyncSessionItem> = serde_json::from_value(inv_json.get("items").cloned().unwrap_or(json!([]))).unwrap_or_default();
    let remote_items: Vec<SyncSessionItem> = raw_items
        .into_iter()
        .filter(|x| is_safe_session_segment(&x.proj) && is_safe_session_segment(&x.id) && is_safe_session_segment(&x.file_name))
        .filter(|x| {
            let Some(cf) = opts.cwd else { return true };
            !x.cwd.is_empty() && Path::new(&map_peer_path(&x.cwd, &remote_home, &local_home, peer.path_map.as_ref())) == cf
        })
        .collect();

    let local_items = scan_local_sessions(opts.include_tmp, since_ms, limit, opts.session_id, opts.cwd);
    let mut store = load_sync_state();
    let prev = store.get(peer_name).cloned().unwrap_or_default();
    let plan = plan_session_sync(&local_items, &remote_items, &prev, opts.direction);

    let pulls: Vec<&SyncAction> = plan.iter().filter(|a| a.action == "pull" && a.remote.is_some()).collect();
    let pushes: Vec<&SyncAction> = plan.iter().filter(|a| a.action == "push" && a.local.is_some()).collect();
    let skipped = plan.iter().filter(|a| a.action == "skip").count();
    let conflicts = plan.iter().filter(|a| a.reason.starts_with("conflict-")).count();

    if opts.dry_run {
        return Ok(SyncSummary {
            peer: peer_name.into(),
            pulled: pulls.len(),
            pushed: pushes.len(),
            skipped,
            conflicts,
            titles_merged: 0,
            dry_run: true,
            transport: if use_peerd { "peerd-tls".into() } else { "ssh".into() },
            elapsed_ms: t0.elapsed().as_millis() as u64,
            actions: plan.into_iter().filter(|a| a.action != "skip").collect(),
        });
    }

    let mut next_state = prev;
    let mut pulled = 0usize;
    let mut pushed = 0usize;

    if !pulls.is_empty() {
        let rels: Vec<String> = pulls.iter().filter_map(|a| a.remote.as_ref().map(|r| r.file_rel.clone())).collect();
        let batch_bytes = if use_peerd {
            let c = cred.as_ref().unwrap();
            let client = pinned_client(&c.fingerprint);
            let auth = format!("Bearer {}", c.token);
            let url = format!("{}/v1/sessions/pull", c.url.trim_end_matches('/'));
            let req = http::Request::builder()
                .method(Method::POST)
                .uri(url)
                .header("authorization", &auth)
                .header("content-type", "application/json")
                .body(Full::new(Bytes::from(serde_json::to_vec(&json!({ "files": rels })).unwrap())))
                .map_err(|e| e.to_string())?;
            let res = client.request(req).await.map_err(|e| e.to_string())?;
            res.into_body().collect().await.map_err(|e| e.to_string())?.to_bytes().to_vec()
        } else {
            ssh_pull_batch(&targets, &rels, opts.timeout_ms).await?
        };
        let pulled_files = decode_batch_frames(&batch_bytes)?;
        let root = sessions_root();
        let rem_map: BTreeMap<&str, &SyncSessionItem> = pulls.iter().filter_map(|a| a.remote.as_ref().map(|r| (r.file_rel.as_str(), r))).collect();
        for (rel, mtime_ms, data) in pulled_files {
            let Some(rem) = rem_map.get(rel.as_str()) else { continue };
            let mapped_cwd = map_peer_path(&rem.cwd, &remote_home, &local_home, peer.path_map.as_ref());
            let dest_proj = if !mapped_cwd.is_empty() { project_key(&mapped_cwd) } else { rem.proj.clone() };
            let dest_dir = root.join(&dest_proj).join(&rem.id);
            let dest_file = dest_dir.join(&rem.file_name);
            let bytes = if !mapped_cwd.is_empty() {
                rewrite_session_header_cwd(&data, &mapped_cwd).unwrap_or(data)
            } else {
                data
            };
            write_atomic(&dest_file, &bytes, 0o600)?;
            set_mtime(&dest_file, mtime_ms.max(rem.mtime_ms));
            if let Ok(st) = fs::metadata(&dest_file) {
                let lm = st.modified().ok().and_then(|t| t.duration_since(UNIX_EPOCH).ok()).map(|d| d.as_millis() as u64).unwrap_or(rem.mtime_ms);
                next_state.insert(rem.id.clone(), SyncBaseline {
                    local_mtime_ms: lm,
                    local_size: st.len(),
                    remote_mtime_ms: rem.mtime_ms,
                    remote_size: rem.size,
                });
            }
            pulled += 1;
        }
    }

    if !pushes.is_empty() {
        let root = sessions_root();
        let mut push_entries = Vec::new();
        let mut pushed_meta = Vec::new();
        for act in &pushes {
            let Some(loc) = &act.local else { continue };
            let src_file = root.join(&loc.file_rel);
            let Ok(raw) = fs::read(&src_file) else { continue };
            let rem_cwd = map_peer_path(&loc.cwd, &local_home, &remote_home, inv_pm.as_ref());
            let rem_proj = if !rem_cwd.is_empty() { project_key(&rem_cwd) } else { loc.proj.clone() };
            let rem_rel = format!("{rem_proj}/{}/{}", loc.id, loc.file_name);
            let rewritten = if !rem_cwd.is_empty() {
                rewrite_session_header_cwd(&raw, &rem_cwd).unwrap_or(raw)
            } else {
                raw
            };
            let rem_size = rewritten.len() as u64;
            let b64 = base64::engine::general_purpose::STANDARD.encode(&rewritten);
            push_entries.push(json!({
                "fileRel": rem_rel,
                "cwd": rem_cwd,
                "mtimeMs": loc.mtime_ms,
                "dataB64": b64,
            }));
            pushed_meta.push((loc.id.clone(), loc.mtime_ms, loc.size, loc.mtime_ms, rem_size));
        }

        if !push_entries.is_empty() {
            let local_titles = custom_titles();
            let body = json!({ "entries": push_entries, "titles": local_titles });
            if use_peerd {
                let c = cred.as_ref().unwrap();
                let client = pinned_client(&c.fingerprint);
                let auth = format!("Bearer {}", c.token);
                let url = format!("{}/v1/sessions/push", c.url.trim_end_matches('/'));
                let (st, _) = http_post_json_with(&client, &url, &[("authorization", &auth)], &body, 30_000).await?;
                if !st.is_success() {
                    return Err(format!("peerd push failed HTTP {}", st.as_u16()));
                }
            } else {
                ssh_push_batch(&targets, &body, opts.timeout_ms).await?;
            }
            for (id, lm, ls, rm, rs) in pushed_meta {
                next_state.insert(id, SyncBaseline {
                    local_mtime_ms: lm,
                    local_size: ls,
                    remote_mtime_ms: rm,
                    remote_size: rs,
                });
                pushed += 1;
            }
        }
    }

    let mut titles_merged = 0usize;
    let local_titles = custom_titles();
    if let Some(rt) = inv_json.get("titles").and_then(|x| x.as_object()) {
        for (sid, val) in rt {
            if let Some(t) = val.as_str() {
                if !t.is_empty() && !local_titles.contains_key(sid) && rename_session(sid, t).is_ok() {
                    titles_merged += 1;
                }
            }
        }
    }

    store.insert(peer_name.into(), next_state);
    save_sync_state(&store);

    let mut cfg = load_config();
    if let Some(p) = cfg.peers.as_mut().and_then(|m| m.get_mut(peer_name)) {
        if !remote_home.is_empty() {
            p.remote_home = Some(remote_home);
        }
        p.last_sync_at = Some(now_ms);
        let _ = save_config(&cfg);
    }

    Ok(SyncSummary {
        peer: peer_name.into(),
        pulled,
        pushed,
        skipped,
        conflicts,
        titles_merged,
        dry_run: false,
        transport: if use_peerd { "peerd-tls".into() } else { "ssh".into() },
        elapsed_ms: t0.elapsed().as_millis() as u64,
        actions: plan.into_iter().filter(|a| a.action != "skip").collect(),
    })
}

fn decode_batch_frames(buf: &[u8]) -> Result<Vec<(String, u64, Vec<u8>)>, String> {
    let mut out = Vec::new();
    let mut pos = 0usize;
    while pos + 20 <= buf.len() {
        let rel_len = u32::from_le_bytes(buf[pos..pos + 4].try_into().unwrap()) as usize;
        pos += 4;
        if pos + rel_len + 16 > buf.len() {
            return Err("truncated batch header".into());
        }
        let rel = String::from_utf8_lossy(&buf[pos..pos + rel_len]).to_string();
        pos += rel_len;
        let data_len = u64::from_le_bytes(buf[pos..pos + 8].try_into().unwrap()) as usize;
        pos += 8;
        let mtime_ms = u64::from_le_bytes(buf[pos..pos + 8].try_into().unwrap());
        pos += 8;
        if pos + data_len > buf.len() {
            return Err("truncated batch payload".into());
        }
        out.push((rel, mtime_ms, buf[pos..pos + data_len].to_vec()));
        pos += data_len;
    }
    Ok(out)
}

async fn ssh_inventory(targets: &[&str], req: &Value, timeout_ms: u64) -> Result<Value, String> {
    let py = r#"python3 -c '
import json, os, re, subprocess, sys
os.environ["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + os.environ.get("PATH", "")
req = json.loads(sys.stdin.read() or "{}")
root = os.path.expanduser("~/.dsh/sessions")
since_ms = req.get("sinceMs") or 0
limit = req.get("limit") or 250
include_tmp = bool(req.get("includeTmp"))
target_id = req.get("sessionId") or ""
target_cwd = req.get("remoteCwd") or ""
target_proj = req.get("remoteProj") or ""
temp_re = re.compile(r"^--(private-)?(var-folders|tmp)-", re.I)
log_re = re.compile(r"^session(?:\.v(\d+))?\.jsonl(?:\.zstd)?$")
items = []
if os.path.isdir(root):
  for proj in os.listdir(root):
    if proj.startswith("."): continue
    if target_proj and proj != target_proj: continue
    if not include_tmp and temp_re.match(proj): continue
    pdir = os.path.join(root, proj)
    if not os.path.isdir(pdir): continue
    for sid in os.listdir(pdir):
      if sid.startswith("."): continue
      if target_id and sid != target_id and not sid.startswith(target_id): continue
      sdir = os.path.join(pdir, sid)
      if not os.path.isdir(sdir): continue
      best = None
      for f in os.listdir(sdir):
        m = log_re.match(f)
        if m:
          v = int(m.group(1) or 0)
          if best is None or v > best[0]: best = (v, f)
      if not best: continue
      full = os.path.join(sdir, best[1])
      st = os.stat(full)
      ms = st.st_mtime * 1000.0
      if since_ms and ms < since_ms: continue
      items.append((ms, st.st_size, proj, sid, best[1], full))
items.sort(key=lambda x: x[0], reverse=True)
def read_h(p):
  try:
    with open(p, "rb") as fp: head = fp.read(65536)
    if head[:4] == b"\x28\xb5\x2f\xfd":
      r = subprocess.run(["zstd", "-dc", "--", p], capture_output=True, timeout=3)
      if r.returncode != 0: return None
      line = r.stdout.split(b"\n", 1)[0].decode("utf-8", "replace")
    else: line = head.split(b"\n", 1)[0].decode("utf-8", "replace")
    return json.loads(line)
  except Exception: return None
out_items = []
for ms, sz, proj, sid, fname, full in items:
  h = read_h(full)
  if not h or not h.get("id") or h.get("origin") == "subagent" or h.get("parentSession"): continue
  cwd = h.get("cwd") or ""
  if target_cwd and (not cwd or os.path.normpath(cwd) != os.path.normpath(target_cwd)): continue
  out_items.append({"id": h["id"], "proj": proj, "fileName": fname, "fileRel": f"{proj}/{sid}/{fname}", "cwd": cwd, "mtimeMs": ms, "size": sz})
  if limit and len(out_items) >= limit: break
tp = os.path.expanduser("~/.bs/session-titles.json")
titles = json.load(open(tp)) if os.path.exists(tp) else {}
print(json.dumps({"home": os.path.expanduser("~"), "items": out_items, "titles": titles}))
'"#;
    let stdin = serde_json::to_vec(req).map_err(|e| e.to_string())?;
    let (_target, out) = run_ssh(targets, py, Some(&stdin), timeout_ms).await?;
    serde_json::from_slice(&out).map_err(|e| format!("bad inventory JSON: {e}"))
}

async fn ssh_pull_batch(targets: &[&str], rels: &[String], timeout_ms: u64) -> Result<Vec<u8>, String> {
    let py = r#"python3 -c '
import json, os, re, struct, sys
root = os.path.realpath(os.path.expanduser("~/.dsh/sessions"))
files = json.loads(sys.stdin.read() or "[]")
out = sys.stdout.buffer
fname_re = re.compile(r"^session(?:\.v\d+)?\.jsonl(?:\.zstd)?$")
sid_re = re.compile(r"^[A-Za-z0-9_-]+$")
for rel in files:
  if not isinstance(rel, str): continue
  parts = rel.split("/")
  if len(parts) != 3: continue
  proj, sid, fname = parts
  if not proj or proj.startswith(".") or "\\" in proj or "\x00" in proj: continue
  if not sid_re.match(sid) or not fname_re.match(fname): continue
  full = os.path.realpath(os.path.join(root, proj, sid, fname))
  if not full.startswith(root + os.sep): continue
  if not os.path.isfile(full): continue
  data = open(full, "rb").read()
  ms = int(os.stat(full).st_mtime * 1000)
  rb = rel.encode("utf-8")
  out.write(struct.pack("<I", len(rb)) + rb + struct.pack("<QQ", len(data), ms) + data)
out.flush()
'"#;
    let stdin = serde_json::to_vec(rels).map_err(|e| e.to_string())?;
    let (_t, stdout) = run_ssh(targets, py, Some(&stdin), timeout_ms).await?;
    Ok(stdout)
}

async fn ssh_push_batch(targets: &[&str], body: &Value, timeout_ms: u64) -> Result<(), String> {
    let py = r#"python3 -c '
import base64, json, os, re, sys
req = json.loads(sys.stdin.read())
root = os.path.realpath(os.path.expanduser("~/.dsh/sessions"))
os.makedirs(root, mode=0o700, exist_ok=True)
fname_re = re.compile(r"^session(?:\.v\d+)?\.jsonl(?:\.zstd)?$")
sid_re = re.compile(r"^[A-Za-z0-9_-]+$")
for ent in req.get("entries", []):
  rel = ent.get("fileRel")
  if not isinstance(rel, str): continue
  parts = rel.split("/")
  if len(parts) != 3: continue
  proj, sid, fname = parts
  if not proj or proj.startswith(".") or "\\" in proj or "\x00" in proj: continue
  if not sid_re.match(sid) or not fname_re.match(fname): continue
  dest_dir = os.path.abspath(os.path.join(root, proj, sid))
  if not dest_dir.startswith(root + os.sep): continue
  os.makedirs(dest_dir, mode=0o700, exist_ok=True)
  real_dir = os.path.realpath(dest_dir)
  if not real_dir.startswith(root + os.sep): continue
  full = os.path.join(real_dir, fname)
  if os.path.islink(full): continue
  raw = base64.b64decode(ent["dataB64"])
  tmp = f"{full}.{os.getpid()}.tmp"
  with open(tmp, "wb") as fp: fp.write(raw)
  os.chmod(tmp, 0o600)
  os.replace(tmp, full)
  ms = ent.get("mtimeMs") or 0
  if ms: os.utime(full, (ms / 1000.0, ms / 1000.0))
titles = req.get("titles") or {}
if titles:
  tp = os.path.expanduser("~/.bs/session-titles.json")
  os.makedirs(os.path.dirname(tp), exist_ok=True)
  cur = json.load(open(tp)) if os.path.exists(tp) else {}
  changed = False
  for k, v in titles.items():
    if v and not cur.get(k): cur[k] = v; changed = True
  if changed:
    with open(tp, "w") as fp: json.dump(cur, fp, indent=2)
'"#;
    let stdin = serde_json::to_vec(body).map_err(|e| e.to_string())?;
    let _ = run_ssh(targets, py, Some(&stdin), timeout_ms).await?;
    Ok(())
}

pub async fn sync_single_session_to_peers(session_id: &str, cfg: &BsConfig) {
    let Some(peers) = &cfg.peers else { return };
    for (name, peer) in peers {
        if peer.auto_sync != Some(true) {
            continue;
        }
        let _ = sync_sessions_with_peer(
            name,
            peer,
            SyncOptions {
                direction: "push",
                session_id: Some(session_id),
                timeout_ms: 4000,
                ..Default::default()
            },
        )
        .await;
    }
}

pub async fn pull_session_from_peers(session_id: Option<&str>, cwd: Option<&Path>, cfg: &BsConfig) -> bool {
    let Some(peers) = &cfg.peers else { return false };
    for (name, peer) in peers {
        if peer.auto_sync != Some(true) {
            continue;
        }
        if let Ok(sum) = sync_sessions_with_peer(
            name,
            peer,
            SyncOptions {
                direction: "pull",
                session_id,
                cwd,
                all: session_id.is_some(),
                timeout_ms: 5000,
                ..Default::default()
            },
        )
        .await
        {
            if sum.pulled > 0 {
                return true;
            }
        }
    }
    false
}

#[derive(Default, Debug)]
pub struct ImportResult {
    pub imported_local: Vec<String>,
    pub imported_api: Vec<String>,
    pub imported_keys: Vec<String>,
    pub openrouter_models: usize,
    pub transport: String,
}

pub async fn import_from_peer(
    peer_name: &str,
    peer: &PeerConfig,
    local: bool,
    api: bool,
    with_keys: bool,
    force: bool,
) -> Result<ImportResult, String> {
    let mut res = ImportResult::default();
    let probe = probe_peer(Some(peer_name), peer).await;
    if !probe.reachable {
        return Err(format!("peer {peer_name} unreachable: {}", probe.error.unwrap_or_default()));
    }
    res.transport = probe.transport.clone();

    let export_val: Value = if let Some(cred) = resolve_peerd_cred(Some(peer_name), peer) {
        let client = pinned_client(&cred.fingerprint);
        let auth = format!("Bearer {}", cred.token);
        let url = format!("{}/v1/import", cred.url.trim_end_matches('/'));
        match http_post_json_with(&client, &url, &[("authorization", &auth)], &json!({ "withKeys": with_keys }), 6000).await {
            Ok((st, val)) if st.is_success() => val,
            _ => Value::Null,
        }
    } else {
        Value::Null
    };

    let export_val = if export_val.is_null() {
        let cfg = load_config();
        let targets = cfg.peers.as_ref().map(|ps| ssh_target_order(peer_name, ps)).unwrap_or_else(|| vec![peer.ssh.as_str()]);
        let py = format!(
            r#"python3 -c '
import json, os
os.environ["PATH"] = "/opt/homebrew/bin:/usr/local/bin:" + os.environ.get("PATH", "")
cp = os.path.expanduser("~/.bs/config.json")
kp = os.path.expanduser("~/.bs/keys.json")
c = json.load(open(cp)) if os.path.exists(cp) else {{}}
provs = {{}}
for k, v in (c.get("providers") or {{}}).items():
  if isinstance(v, dict) and not v.get("sshTunnel"):
    pv = dict(v)
    if "headers" in pv and isinstance(pv["headers"], dict):
      pv["headers"] = {{hk: "••••" for hk in pv["headers"]}}
    provs[k] = pv
keys = json.load(open(kp)) if ({wk} and os.path.exists(kp)) else {{}}
print(json.dumps({{"providers": provs, "openrouterModels": c.get("openrouterModels") or [], "keys": keys}}))
'"#,
            wk = if with_keys { "True" } else { "False" }
        );
        let (_t, out) = run_ssh(&targets, &py, None, 8000).await?;
        serde_json::from_slice(&out).unwrap_or(Value::Null)
    } else {
        export_val
    };

    let mut cfg = load_config();
    if local {
        for srv in &probe.live_servers {
            let pname = if srv.port == 11434 {
                format!("{peer_name}-ollama")
            } else if srv.port == 1234 {
                format!("{peer_name}-lmstudio")
            } else {
                format!("{peer_name}-{}", srv.port)
            };
            if cfg.providers.contains_key(&pname) && !force {
                continue;
            }
            cfg.providers.insert(
                pname.clone(),
                ProviderConfig {
                    base_url: format!("http://127.0.0.1:{}/v1", srv.port),
                    models: srv.models.clone(),
                    no_key: Some(true),
                    ssh_tunnel: Some(SshTunnelConfig {
                        host: peer_name.to_string(),
                        remote_port: srv.port,
                        remote_host: Some("127.0.0.1".into()),
                        local_port: None,
                    }),
                    ..Default::default()
                },
            );
            res.imported_local.push(pname);
        }
    }

    if api {
        if let Some(provs) = export_val.get("providers").and_then(|x| x.as_object()) {
            for (name, pv) in provs {
                if let Ok(pc) = serde_json::from_value::<ProviderConfig>(pv.clone()) {
                    if crate::local_opt::is_loopback_url(Some(&pc.base_url)) || pc.native == Some(true) {
                        continue;
                    }
                    if cfg.providers.contains_key(name) && !force {
                        continue;
                    }
                    cfg.providers.insert(name.clone(), pc);
                    res.imported_api.push(name.clone());
                }
            }
        }
        if let Some(orm) = export_val.get("openrouterModels").and_then(|x| x.as_array()) {
            for m in orm.iter().filter_map(|x| x.as_str()) {
                if !cfg.openrouter_models.iter().any(|x| x == m) {
                    cfg.openrouter_models.push(m.to_string());
                    res.openrouter_models += 1;
                }
            }
        }
    }

    if with_keys {
        if let Some(keys) = export_val.get("keys").and_then(|x| x.as_object()) {
            let cur = all_keys(&cfg);
            for (k, val) in keys {
                if let Some(s) = val.as_str() {
                    if !s.is_empty() && (!cur.contains_key(k) || force) {
                        if save_key(k, s).is_ok() {
                            res.imported_keys.push(k.clone());
                        }
                    }
                }
            }
        }
    }

    save_config(&cfg)?;
    Ok(res)
}

#[derive(Default)]
pub struct TunnelManager {
    children: BTreeMap<String, (Child, u16)>,
}

impl TunnelManager {
    /// Returns effective (base_url, optional_peerd_fingerprint, optional_peerd_bearer) for a provider!
    /// Prefers direct pinned-TLS `peerd` proxy (~0 ms setup, zero SSH process!), falling back to
    /// multiplexed SSH `-L` tunnel only when `peerd` is not paired or unreachable.
    pub async fn resolve_route(&mut self, provider: &str, cfg: &BsConfig) -> Result<(String, Option<String>, Option<String>), String> {
        if provider == "openrouter" {
            return Ok((crate::providers::OPENROUTER_BASE.to_string(), None, None));
        }
        let pc = cfg
            .providers
            .get(provider)
            .ok_or_else(|| format!("unknown provider {provider}"))?;
        let Some(tun) = &pc.ssh_tunnel else {
            return Ok((pc.base_url.clone(), None, None));
        };

        let peers = cfg.peers.as_ref();
        let peer_cfg = peers.and_then(|m| m.get(&tun.host));
        if let Some(p) = peer_cfg {
            if let Some(cred) = resolve_peerd_cred(Some(&tun.host), p) {
                let probe_url = format!("{}/v1/status", cred.url.trim_end_matches('/'));
                let client = pinned_client(&cred.fingerprint);
                let auth = format!("Bearer {}", cred.token);
                if let Ok((st, _)) = http_get_bytes_with(&client, &probe_url, &[("authorization", &auth)], 600).await {
                    if st.is_success() {
                        let proxy_url = format!(
                            "{}/v1/proxy/{}/v1",
                            cred.url.trim_end_matches('/'),
                            tun.remote_port
                        );
                        return Ok((proxy_url, Some(cred.fingerprint), Some(cred.token)));
                    }
                }
            }
        }

        let local_port = self.open_ssh_tunnel(provider, tun, peers).await?;
        Ok((format!("http://127.0.0.1:{local_port}/v1"), None, None))
    }

    async fn open_ssh_tunnel(&mut self, key: &str, tun: &SshTunnelConfig, peers: Option<&BTreeMap<String, PeerConfig>>) -> Result<u16, String> {
        if let Some((ch, port)) = self.children.get_mut(key) {
            if ch.try_wait().ok().flatten().is_none() {
                return Ok(*port);
            }
        }
        let local_port = if let Some(p) = tun.local_port {
            p
        } else {
            let l = TcpListener::bind(("127.0.0.1", 0)).map_err(|e| e.to_string())?;
            l.local_addr().map_err(|e| e.to_string())?.port()
        };
        let remote_host = tun.remote_host.as_deref().unwrap_or("127.0.0.1");
        if !valid_ssh_host(remote_host) {
            return Err(format!("invalid remote host {remote_host}"));
        }
        let empty = BTreeMap::new();
        let targets = ssh_target_order(&tun.host, peers.unwrap_or(&empty));
        let mut last_err = String::new();
        for t in targets {
            if !valid_ssh_host(t) {
                continue;
            }
            let mut cmd = Command::new("ssh");
            for a in ssh_control_args() {
                cmd.arg(a);
            }
            cmd.args([
                "-o",
                "ExitOnForwardFailure=yes",
                "-N",
                "-L",
                &format!("127.0.0.1:{local_port}:{remote_host}:{}", tun.remote_port),
                "--",
                t,
            ]);
            cmd.stdin(Stdio::null()).stdout(Stdio::null()).stderr(Stdio::null());
            let Ok(mut child) = cmd.spawn() else { continue };
            let deadline = Instant::now() + Duration::from_secs(5);
            let mut ready = false;
            while Instant::now() < deadline {
                if let Ok(Some(_)) = child.try_wait() {
                    break;
                }
                if tokio::net::TcpStream::connect(("127.0.0.1", local_port)).await.is_ok() {
                    ready = true;
                    break;
                }
                tokio::time::sleep(Duration::from_millis(25)).await;
            }
            if ready {
                self.children.insert(key.to_string(), (child, local_port));
                return Ok(local_port);
            }
            let _ = child.kill();
            let _ = child.wait();
            last_err = format!("ssh tunnel via {t} did not come up");
        }
        Err(if last_err.is_empty() { format!("failed to open SSH tunnel for {key}") } else { last_err })
    }

    pub fn close_all(&mut self) {
        for (_, (mut ch, _)) in std::mem::take(&mut self.children) {
            let _ = ch.kill();
            let _ = ch.wait();
        }
    }
}

impl Drop for TunnelManager {
    fn drop(&mut self) {
        self.close_all();
    }
}

pub fn reanchor_if_missing_cwd(id_or_query: &str, cwd: &Path) -> Option<crate::sessions::SessionMeta> {
    let found = crate::sessions::find_session(id_or_query, None)?;
    if !found.cwd.is_empty() && Path::new(&found.cwd) != cwd && !Path::new(&found.cwd).exists() {
        return reanchor_session_cwd(&found, cwd).ok();
    }
    Some(found)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn validation_and_path_mapping() {
        assert!(valid_peer_name("mac"));
        assert!(!valid_peer_name("-bad"));
        assert!(valid_ssh_host("workstation"));
        assert!(!valid_ssh_host("-oProxyCommand=id"));
        assert!(!valid_ssh_host("bad host;rm"));
        assert!(!valid_ssh_host("host\nrm"));
        assert!(is_safe_session_segment("--Users-alice-src-demo--"));
        assert!(!is_safe_session_segment("../etc"));

        let mut pm = BTreeMap::new();
        pm.insert("/Users/alice/work".into(), "/mnt/work".into());
        assert_eq!(
            map_peer_path("/Users/alice/src/demo", "/Users/alice", "/home/bob", Some(&pm)),
            "/home/bob/src/demo"
        );
        assert_eq!(
            map_peer_path("/Users/alice/work/repo", "/Users/alice", "/home/bob", Some(&pm)),
            "/mnt/work/repo"
        );
    }

    #[test]
    fn batch_frame_roundtrip() {
        let mut buf = Vec::new();
        let rel = "--proj--/s1/session.v4.jsonl.zstd";
        let data = b"hello-zstd";
        buf.extend_from_slice(&(rel.len() as u32).to_le_bytes());
        buf.extend_from_slice(rel.as_bytes());
        buf.extend_from_slice(&(data.len() as u64).to_le_bytes());
        buf.extend_from_slice(&123456u64.to_le_bytes());
        buf.extend_from_slice(data);
        let decoded = decode_batch_frames(&buf).unwrap();
        assert_eq!(decoded.len(), 1);
        assert_eq!(decoded[0].0, rel);
        assert_eq!(decoded[0].1, 123456);
        assert_eq!(decoded[0].2, data);
    }
}
