use crate::brand::{COMMAND, NAME, VERSION};
use crate::config::{paths, write_json_atomic, BsConfig};
use http_body_util::{BodyExt, Empty};
use hyper::body::Bytes;
use hyper::Request;
use hyper_util::rt::TokioIo;
use serde::{Deserialize, Serialize};
use sha2::{Digest, Sha256};
use std::cmp::Ordering;
use std::collections::BTreeMap;
use std::env;
use std::fs::{self, File};
use std::io::{BufReader, Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::path::{Path, PathBuf};
use std::process::Stdio;
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use tokio::net::TcpStream;
use tokio::process::Command;
use tokio::time::timeout;
use tokio_rustls::TlsConnector;
use url::Url;

pub const DEFAULT_UPDATE_REPO: &str = "Balllvin/BS";
pub const CHECK_TTL_MS: u64 = 24 * 60 * 60 * 1000;
pub const NOTICE_TTL_MS: u64 = 24 * 60 * 60 * 1000;

pub fn update_repo() -> String {
    env::var("BSCODE_UPDATE_REPO")
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| DEFAULT_UPDATE_REPO.to_string())
}

fn valid_repo(repo: &str) -> bool {
    let Some((owner, name)) = repo.split_once('/') else {
        return false;
    };
    let ok_seg = |s: &str| {
        !s.is_empty()
            && s.chars()
                .all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '.' || c == '-')
    };
    ok_seg(owner) && ok_seg(name) && !name.contains('/')
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "lowercase")]
pub enum Channel {
    Stable,
    Beta,
}

impl Default for Channel {
    fn default() -> Self {
        Self::Stable
    }
}

impl std::fmt::Display for Channel {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Stable => f.write_str("stable"),
            Self::Beta => f.write_str("beta"),
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct SemVer {
    pub major: u64,
    pub minor: u64,
    pub patch: u64,
    pub pre: Vec<String>,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
#[serde(rename_all = "camelCase")]
pub struct ReleaseAsset {
    pub name: String,
    pub api_url: String,
    pub download_url: String,
    pub size: u64,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub struct Release {
    pub tag: String,
    pub version: String,
    pub prerelease: bool,
    pub draft: bool,
    pub notes: String,
    pub published: String,
    pub assets: Vec<ReleaseAsset>,
}

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq, Eq)]
pub struct UpdateStatus {
    pub current_version: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub latest_version: Option<String>,
    pub update_available: bool,
    pub channel: Channel,
    pub repo: String,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub via: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub checked_at: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub error: Option<String>,
    pub notice_enabled: bool,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
pub struct UpdateCache {
    pub checked_at: u64,
    pub channel: Channel,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub latest_version: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub via: Option<String>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub notified_at: Option<u64>,
    #[serde(default, skip_serializing_if = "Option::is_none")]
    pub notified_version: Option<String>,
}

// ---------- versions ----------

pub fn parse_version(v: &str) -> Option<SemVer> {
    let s = v.trim();
    let s = s.strip_prefix('v').unwrap_or(s);
    let core_and_pre = s.split('+').next()?;
    let (core, pre_part) = match core_and_pre.split_once('-') {
        Some((c, p)) => (c, Some(p)),
        None => (core_and_pre, None),
    };
    let mut parts = core.split('.');
    let major = parts.next()?.parse::<u64>().ok()?;
    let minor = parts.next()?.parse::<u64>().ok()?;
    let patch = parts.next()?.parse::<u64>().ok()?;
    if parts.next().is_some() {
        return None;
    }
    let pre = if let Some(p) = pre_part {
        if p.is_empty() {
            return None;
        }
        let mut ids = Vec::new();
        for id in p.split('.') {
            if id.is_empty()
                || !id
                    .chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '-')
            {
                return None;
            }
            ids.push(id.to_string());
        }
        ids
    } else {
        Vec::new()
    };
    Some(SemVer {
        major,
        minor,
        patch,
        pre,
    })
}

/// Semver precedence. Unparseable versions sort lowest.
pub fn compare_versions(a: &str, b: &str) -> Ordering {
    match (parse_version(a), parse_version(b)) {
        (None, None) => Ordering::Equal,
        (Some(_), None) => Ordering::Greater,
        (None, Some(_)) => Ordering::Less,
        (Some(x), Some(y)) => {
            let ord = (x.major, x.minor, x.patch).cmp(&(y.major, y.minor, y.patch));
            if ord != Ordering::Equal {
                return ord;
            }
            match (x.pre.is_empty(), y.pre.is_empty()) {
                (true, true) => Ordering::Equal,
                (true, false) => Ordering::Greater,
                (false, true) => Ordering::Less,
                (false, false) => {
                    for (p, q) in x.pre.iter().zip(y.pre.iter()) {
                        let p_num = p.bytes().all(|c| c.is_ascii_digit());
                        let q_num = q.bytes().all(|c| c.is_ascii_digit());
                        let seg_ord = match (p_num, q_num) {
                            (true, true) => {
                                let pn = p.parse::<u128>().unwrap_or(0);
                                let qn = q.parse::<u128>().unwrap_or(0);
                                pn.cmp(&qn)
                            }
                            (true, false) => Ordering::Less,
                            (false, true) => Ordering::Greater,
                            (false, false) => p.cmp(q),
                        };
                        if seg_ord != Ordering::Equal {
                            return seg_ord;
                        }
                    }
                    x.pre.len().cmp(&y.pre.len())
                }
            }
        }
    }
}

pub fn pick_latest(releases: &[Release], channel: Channel) -> Option<&Release> {
    releases
        .iter()
        .filter(|r| {
            if r.draft {
                return false;
            }
            let Some(sv) = parse_version(&r.version) else {
                return false;
            };
            channel == Channel::Beta || (!r.prerelease && sv.pre.is_empty())
        })
        .max_by(|a, b| compare_versions(&a.version, &b.version))
}

// ---------- settings ----------

pub fn update_notice_enabled(cfg: &BsConfig) -> bool {
    if !cfg.update_check {
        return false;
    }
    for k in ["BSCODE_NO_UPDATE_CHECK", "BS_NO_UPDATE_CHECK"] {
        if let Ok(v) = env::var(k) {
            let t = v.trim();
            if !t.is_empty() && t != "0" && !t.eq_ignore_ascii_case("false") {
                return false;
            }
        }
    }
    if env::var("CI").ok().is_some_and(|v| !v.is_empty()) {
        return false;
    }
    true
}

pub fn channel_of(cfg: &BsConfig) -> Channel {
    let raw = env::var("BSCODE_UPDATE_CHANNEL")
        .ok()
        .filter(|s| !s.trim().is_empty())
        .unwrap_or_else(|| cfg.update_channel.clone());
    if raw.trim().eq_ignore_ascii_case("beta") {
        Channel::Beta
    } else {
        Channel::Stable
    }
}

// ---------- fetching ----------

fn gh_token() -> Option<String> {
    env::var("GITHUB_TOKEN")
        .ok()
        .filter(|s| !s.trim().is_empty())
        .or_else(|| env::var("GH_TOKEN").ok().filter(|s| !s.trim().is_empty()))
}

fn local_stage_dir() -> Option<PathBuf> {
    env::var("BSCODE_UPDATE_STAGE_DIR")
        .ok()
        .map(|s| s.trim().to_string())
        .filter(|s| !s.is_empty())
        .map(PathBuf::from)
}

pub fn parse_releases_json(body: &str) -> Result<Vec<Release>, String> {
    let arr: Vec<serde_json::Value> =
        serde_json::from_str(body).map_err(|e| format!("invalid releases json: {e}"))?;
    let mut out = Vec::with_capacity(arr.len());
    for r in arr {
        let tag = r
            .get("tag_name")
            .and_then(|v| v.as_str())
            .or_else(|| r.get("tag").and_then(|v| v.as_str()))
            .unwrap_or("")
            .to_string();
        if tag.is_empty() {
            continue;
        }
        let version = r
            .get("version")
            .and_then(|v| v.as_str())
            .map(str::to_string)
            .unwrap_or_else(|| tag.strip_prefix('v').unwrap_or(&tag).to_string());
        let prerelease = r.get("prerelease").and_then(|v| v.as_bool()).unwrap_or(false);
        let draft = r.get("draft").and_then(|v| v.as_bool()).unwrap_or(false);
        let notes = r
            .get("body")
            .or_else(|| r.get("notes"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let published = r
            .get("published_at")
            .or_else(|| r.get("published"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let mut assets = Vec::new();
        if let Some(arr_a) = r.get("assets").and_then(|v| v.as_array()) {
            for a in arr_a {
                let name = a
                    .get("name")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                if name.is_empty() {
                    continue;
                }
                let api_url = a
                    .get("url")
                    .or_else(|| a.get("apiUrl"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let download_url = a
                    .get("browser_download_url")
                    .or_else(|| a.get("downloadUrl"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let size = a.get("size").and_then(|v| v.as_u64()).unwrap_or(0);
                assets.push(ReleaseAsset {
                    name,
                    api_url,
                    download_url,
                    size,
                });
            }
        }
        out.push(Release {
            tag,
            version,
            prerelease,
            draft,
            notes,
            published,
            assets,
        });
    }
    Ok(out)
}

async fn gh_api_releases(repo: &str, timeout_ms: u64) -> Result<Vec<Release>, String> {
    let endpoint = format!("repos/{repo}/releases?per_page=30");
    let fut = Command::new("gh")
        .args(["api", &endpoint])
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .output();
    let out = timeout(Duration::from_millis(timeout_ms), fut)
        .await
        .map_err(|_| "gh api timed out".to_string())?
        .map_err(|e| {
            if e.kind() == std::io::ErrorKind::NotFound {
                "ENOENT".to_string()
            } else {
                e.to_string()
            }
        })?;
    if !out.status.success() {
        let err = String::from_utf8_lossy(&out.stderr);
        let first = err.lines().next().unwrap_or("gh failed").trim();
        return Err(first.to_string());
    }
    let stdout = String::from_utf8_lossy(&out.stdout);
    parse_releases_json(&stdout)
}

/// Fetch releases newest-first.
/// Checks local release staging (`BSCODE_UPDATE_STAGE_DIR`), then `GITHUB_TOKEN`/`GH_TOKEN`,
/// then `gh` CLI login, then anonymous GitHub API.
pub async fn fetch_releases(timeout_ms: u64) -> Result<(Vec<Release>, String), String> {
    if let Some(stage_dir) = local_stage_dir() {
        let idx = stage_dir.join("releases.json");
        if idx.is_file() {
            let text = fs::read_to_string(&idx)
                .map_err(|e| format!("read {}: {e}", idx.display()))?;
            let releases = parse_releases_json(&text)?;
            return Ok((releases, "local".to_string()));
        }
    }

    let repo = update_repo();
    if !valid_repo(&repo) {
        return Err(format!("bad update repo: {repo}"));
    }
    let url = format!("https://api.github.com/repos/{repo}/releases?per_page=30");
    let mut errors = Vec::new();

    if let Some(tok) = gh_token() {
        match crate::llm::http_get_text(&url, Some(&tok), timeout_ms).await {
            Ok(body) => match parse_releases_json(&body) {
                Ok(rels) => return Ok((rels, "token".to_string())),
                Err(e) => errors.push(format!("token: {e}")),
            },
            Err(e) => errors.push(format!("token: {e}")),
        }
    }

    match gh_api_releases(&repo, timeout_ms).await {
        Ok(rels) => return Ok((rels, "gh".to_string())),
        Err(e) if e == "ENOENT" => {}
        Err(e) => errors.push(format!("gh: {e}")),
    }

    match crate::llm::http_get_text(&url, None, timeout_ms).await {
        Ok(body) => match parse_releases_json(&body) {
            Ok(rels) => return Ok((rels, "anonymous".to_string())),
            Err(e) => errors.push(format!("anonymous: {e}")),
        },
        Err(e) => errors.push(format!("anonymous: {e}")),
    }

    Err(format!(
        "could not read releases of {repo} ({}). Check your network or run `gh auth login` / set GITHUB_TOKEN.",
        errors.join("; ")
    ))
}

// ---------- cache ----------

pub fn read_cache() -> Option<UpdateCache> {
    let raw = fs::read_to_string(paths().update_check).ok()?;
    serde_json::from_str(&raw).ok()
}

pub fn write_cache(c: &UpdateCache) {
    let _ = write_json_atomic(&paths().update_check, c, 0o600);
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

// ---------- reinstall hint & notes ----------

pub fn reinstall_hint(tag: &str) -> String {
    let repo = update_repo();
    let ver = if tag == "latest" || tag.is_empty() {
        String::new()
    } else {
        format!("BSCODE_VERSION={} ", tag.strip_prefix('v').unwrap_or(tag))
    };
    let dl = if tag == "latest" || tag.is_empty() {
        "latest/download".to_string()
    } else {
        format!("download/{tag}")
    };
    let gh_tag = if tag == "latest" || tag.is_empty() {
        String::new()
    } else {
        format!("{tag} ")
    };
    [
        "Reinstall cleanly with install.sh (keys, config and sessions in ~/.bs are kept):".to_string(),
        format!("  curl -fsSL https://github.com/{repo}/releases/{dl}/install.sh | {ver}sh"),
        format!(
            "  or via gh: gh release download {gh_tag}-R {repo} -p install.sh -D /tmp/bscode-install --clobber && {ver}sh /tmp/bscode-install/install.sh"
        ),
    ]
    .join("\n")
}

pub fn split_integrity(notes: &str) -> (String, String) {
    let lines: Vec<&str> = notes.lines().collect();
    let start = lines.iter().position(|l| {
        let t = l.trim_start();
        t.starts_with("### ") && t[4..].trim_start().starts_with("Integrity")
    });
    let Some(start_idx) = start else {
        return (notes.trim().to_string(), String::new());
    };
    let mut end_idx = lines.len();
    for (offset, l) in lines[start_idx + 1..].iter().enumerate() {
        let t = l.trim_start();
        if t.starts_with("# ") || t.starts_with("## ") || t.starts_with("### ") {
            end_idx = start_idx + 1 + offset;
            break;
        }
    }
    let mut kept = Vec::new();
    kept.extend_from_slice(&lines[..start_idx]);
    kept.extend_from_slice(&lines[end_idx..]);
    let body = kept.join("\n").trim().to_string();
    let integrity = lines[start_idx + 1..end_idx].join("\n").trim().to_string();
    (body, integrity)
}

pub fn changelog_between(releases: &[Release], from: &str, to: &str) -> String {
    let mut picked: Vec<&Release> = releases
        .iter()
        .filter(|r| {
            !r.draft
                && compare_versions(&r.version, from) == Ordering::Greater
                && compare_versions(&r.version, to) != Ordering::Greater
        })
        .collect();
    picked.sort_by(|a, b| compare_versions(&b.version, &a.version));
    let body: String = picked
        .iter()
        .map(|r| {
            let date = if r.published.len() >= 10 {
                format!(" ({})", &r.published[..10])
            } else {
                String::new()
            };
            let (clean, _) = split_integrity(&r.notes);
            let txt = if clean.is_empty() {
                "(no notes)".to_string()
            } else {
                clean
            };
            format!("## {}{date}\n{txt}", r.tag)
        })
        .collect::<Vec<_>>()
        .join("\n\n");
    let target = picked
        .iter()
        .find(|r| compare_versions(&r.version, to) == Ordering::Equal)
        .copied();
    let integrity = target
        .map(|r| split_integrity(&r.notes).1)
        .unwrap_or_default();
    if !body.is_empty() && !integrity.is_empty() {
        format!(
            "{body}\n\n### Integrity of the installed {}\n\n{integrity}",
            target.unwrap().tag
        )
    } else {
        body
    }
}

// ---------- SHA-256 & atomic binary replacement ----------

pub fn sha256_bytes(data: &[u8]) -> String {
    let mut h = Sha256::new();
    h.update(data);
    hex_lower(&h.finalize())
}

pub fn sha256_file(path: &Path) -> Result<String, String> {
    let file = File::open(path).map_err(|e| format!("open {}: {e}", path.display()))?;
    let mut reader = BufReader::with_capacity(64 * 1024, file);
    let mut hasher = Sha256::new();
    let mut buf = [0u8; 64 * 1024];
    loop {
        let n = reader
            .read(&mut buf)
            .map_err(|e| format!("read {}: {e}", path.display()))?;
        if n == 0 {
            break;
        }
        hasher.update(&buf[..n]);
    }
    Ok(hex_lower(&hasher.finalize()))
}

fn hex_lower(bytes: &[u8]) -> String {
    const HEX: &[u8; 16] = b"0123456789abcdef";
    let mut s = String::with_capacity(bytes.len() * 2);
    for &b in bytes {
        s.push(HEX[(b >> 4) as usize] as char);
        s.push(HEX[(b & 0xf) as usize] as char);
    }
    s
}

pub fn parse_sums(text: &str) -> BTreeMap<String, String> {
    let mut map = BTreeMap::new();
    for line in text.lines() {
        let t = line.trim();
        let Some((hash, rest)) = t.split_once(char::is_whitespace) else {
            continue;
        };
        if hash.len() != 64 || !hash.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f')) {
            continue;
        }
        let name = rest.trim().strip_prefix('*').unwrap_or(rest.trim()).trim();
        if !name.is_empty() {
            map.insert(name.to_string(), hash.to_string());
        }
    }
    map
}

pub fn verify_sha256_sums(
    sums: &BTreeMap<String, String>,
    asset_name: &str,
    path: &Path,
) -> Result<String, String> {
    let expected = sums
        .get(asset_name)
        .ok_or_else(|| format!("SHA256SUMS has no entry for {asset_name}"))?;
    let actual = sha256_file(path)?;
    if actual != *expected {
        return Err(format!(
            "checksum mismatch for {asset_name}: expected {expected}, got {actual}"
        ));
    }
    Ok(actual)
}

/// Atomically replace `target_bin` with `staged_bin`.
/// Copies into `target_bin`'s parent directory so `fs::rename` is atomic on the same filesystem.
pub fn replace_binary_atomic(staged_bin: &Path, target_bin: &Path) -> Result<(), String> {
    let parent = target_bin
        .parent()
        .ok_or_else(|| format!("target binary has no parent: {}", target_bin.display()))?;
    fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
    let fname = target_bin
        .file_name()
        .and_then(|s| s.to_str())
        .unwrap_or("bscode");
    let tmp_path = parent.join(format!(".{fname}.new.{}", std::process::id()));

    {
        let mut src =
            BufReader::with_capacity(64 * 1024, File::open(staged_bin).map_err(|e| e.to_string())?);
        let mut dst = File::create(&tmp_path)
            .map_err(|e| format!("create {}: {e}", tmp_path.display()))?;
        std::io::copy(&mut src, &mut dst)
            .map_err(|e| format!("copy to {}: {e}", tmp_path.display()))?;
        dst.sync_all()
            .map_err(|e| format!("fsync {}: {e}", tmp_path.display()))?;
    }
    fs::set_permissions(&tmp_path, fs::Permissions::from_mode(0o755))
        .map_err(|e| format!("chmod {}: {e}", tmp_path.display()))?;
    if let Err(e) = fs::rename(&tmp_path, target_bin) {
        let _ = fs::remove_file(&tmp_path);
        return Err(format!("atomic replace {}: {e}", target_bin.display()));
    }
    Ok(())
}

pub fn expected_binary_asset_names(version: &str) -> Vec<String> {
    let os = env::consts::OS;
    let arch = env::consts::ARCH;
    let arch_alias = match arch {
        "x86_64" => "amd64",
        "aarch64" => "arm64",
        other => other,
    };
    vec![
        format!("bscode-{version}-{os}-{arch}"),
        format!("bscode-{version}-{os}-{arch_alias}"),
        format!("bscode-{os}-{arch}"),
        format!("bscode-{os}-{arch_alias}"),
    ]
}

// ---------- streaming HTTPS download ----------

#[allow(deprecated)]
fn rustls_client_config() -> Result<Arc<rustls::ClientConfig>, String> {
    let mut store = rustls::RootCertStore::empty();
    store.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());
    let cfg = rustls::ClientConfig::builder_with_provider(Arc::new(
        rustls::crypto::ring::default_provider(),
    ))
    .with_safe_default_protocol_versions()
    .map_err(|e| e.to_string())?
    .with_root_certificates(store)
    .with_no_client_auth();
    Ok(Arc::new(cfg))
}

async fn stream_https_get_to_file(
    initial_url: &str,
    bearer: Option<&str>,
    dest: &Path,
    timeout_ms: u64,
) -> Result<String, String> {
    let tls_cfg = rustls_client_config()?;
    let mut cur_url = Url::parse(initial_url).map_err(|e| format!("bad url {initial_url}: {e}"))?;
    let initial_host = cur_url.host_str().unwrap_or("").to_string();

    for _hop in 0..5 {
        if cur_url.scheme() != "https" {
            return Err(format!("refusing non-https download url: {cur_url}"));
        }
        let host = cur_url
            .host_str()
            .ok_or_else(|| "url missing host".to_string())?
            .to_string();
        let port = cur_url.port_or_known_default().unwrap_or(443);
        let addr = format!("{host}:{port}");
        let tcp = timeout(Duration::from_millis(timeout_ms), TcpStream::connect(&addr))
            .await
            .map_err(|_| format!("connect {addr} timed out"))?
            .map_err(|e| format!("connect {addr}: {e}"))?;

        let server_name = rustls_pki_types::ServerName::try_from(host.clone())
            .map_err(|_| format!("invalid dns name {host}"))?;
        let connector = TlsConnector::from(tls_cfg.clone());
        let tls = timeout(Duration::from_millis(timeout_ms), connector.connect(server_name, tcp))
            .await
            .map_err(|_| format!("tls handshake {host} timed out"))?
            .map_err(|e| format!("tls {host}: {e}"))?;

        let (mut sender, conn) = hyper::client::conn::http1::handshake(TokioIo::new(tls))
            .await
            .map_err(|e| format!("http1 handshake: {e}"))?;
        tokio::spawn(async move {
            let _ = conn.await;
        });

        let path_q = match cur_url.query() {
            Some(q) => format!("{}?{q}", cur_url.path()),
            None => cur_url.path().to_string(),
        };
        let mut builder = Request::builder()
            .method("GET")
            .uri(&path_q)
            .header("host", &host)
            .header("user-agent", format!("{COMMAND}/{VERSION}"))
            .header("accept", "application/octet-stream");
        if let Some(tok) = bearer {
            if host == initial_host {
                builder = builder.header("authorization", format!("Bearer {tok}"));
            }
        }
        let req = builder
            .body(Empty::<Bytes>::new())
            .map_err(|e| e.to_string())?;
        let res = timeout(Duration::from_millis(timeout_ms), sender.send_request(req))
            .await
            .map_err(|_| "http request timed out".to_string())?
            .map_err(|e| format!("http send: {e}"))?;

        let status = res.status();
        if status.is_redirection() {
            let loc = res
                .headers()
                .get("location")
                .and_then(|v| v.to_str().ok())
                .ok_or_else(|| format!("redirect {status} missing location"))?;
            cur_url = cur_url.join(loc).map_err(|e| format!("bad redirect {loc}: {e}"))?;
            continue;
        }
        if !status.is_success() {
            return Err(format!("HTTP {status}"));
        }

        let mut file = File::create(dest).map_err(|e| format!("create {}: {e}", dest.display()))?;
        let mut hasher = Sha256::new();
        let mut body = res.into_body();
        while let Some(frame) = timeout(Duration::from_millis(timeout_ms), body.frame())
            .await
            .map_err(|_| "download stream timed out".to_string())?
        {
            let frame = frame.map_err(|e| format!("stream error: {e}"))?;
            if let Some(chunk) = frame.data_ref() {
                file.write_all(chunk)
                    .map_err(|e| format!("write {}: {e}", dest.display()))?;
                hasher.update(chunk);
            }
        }
        file.flush().map_err(|e| e.to_string())?;
        return Ok(hex_lower(&hasher.finalize()));
    }
    Err("too many redirects".to_string())
}

pub async fn download_asset(
    rel: &Release,
    name: &str,
    dest_dir: &Path,
    via: &str,
) -> Result<(PathBuf, String), String> {
    let asset = rel
        .assets
        .iter()
        .find(|a| a.name == name)
        .ok_or_else(|| format!("release {} has no asset {name}", rel.tag))?;
    let fname = Path::new(name)
        .file_name()
        .ok_or_else(|| format!("invalid asset name {name}"))?;
    let dest = dest_dir.join(fname);

    if via == "local" {
        if let Some(stage_dir) = local_stage_dir() {
            let candidates = [
                stage_dir.join(&rel.tag).join(fname),
                stage_dir.join(fname),
            ];
            for src in candidates {
                if src.is_file() {
                    fs::copy(&src, &dest)
                        .map_err(|e| format!("copy {}: {e}", src.display()))?;
                    let hash = sha256_file(&dest)?;
                    return Ok((dest, hash));
                }
            }
        }
        return Err(format!("local staged asset missing: {name}"));
    }

    if via == "gh" {
        let dir_str = dest_dir.to_string_lossy().into_owned();
        let out = timeout(
            Duration::from_millis(120_000),
            Command::new("gh")
                .args([
                    "release",
                    "download",
                    &rel.tag,
                    "-R",
                    &update_repo(),
                    "-p",
                    name,
                    "-D",
                    &dir_str,
                    "--clobber",
                ])
                .output(),
        )
        .await
        .map_err(|_| "gh release download timed out".to_string())?
        .map_err(|e| format!("gh release download failed: {e}"))?;
        if !out.status.success() {
            return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
        }
        let hash = sha256_file(&dest)?;
        return Ok((dest, hash));
    }

    let tok = if via == "token" { gh_token() } else { None };
    let url = if tok.is_some() && !asset.api_url.is_empty() {
        asset.api_url.as_str()
    } else {
        asset.download_url.as_str()
    };
    let hash = stream_https_get_to_file(url, tok.as_deref(), &dest, 120_000).await?;
    Ok((dest, hash))
}

// ---------- high-level status, notice, update ----------

pub async fn check_status(cfg: &BsConfig, channel: Channel) -> UpdateStatus {
    let repo = update_repo();
    let notice_enabled = update_notice_enabled(cfg);
    match fetch_releases(8_000).await {
        Ok((releases, via)) => {
            let latest = pick_latest(&releases, channel);
            let latest_ver = latest.map(|r| r.version.clone());
            let mut cache = read_cache().unwrap_or_default();
            cache.checked_at = now_ms();
            cache.channel = channel;
            cache.latest_version = latest_ver.clone();
            cache.via = Some(via.clone());
            write_cache(&cache);
            let update_available = latest_ver
                .as_deref()
                .is_some_and(|lv| compare_versions(lv, VERSION) == Ordering::Greater);
            UpdateStatus {
                current_version: VERSION.to_string(),
                latest_version: latest_ver,
                update_available,
                channel,
                repo,
                via: Some(via),
                checked_at: Some(chrono::Utc::now().to_rfc3339()),
                error: None,
                notice_enabled,
            }
        }
        Err(e) => UpdateStatus {
            current_version: VERSION.to_string(),
            latest_version: None,
            update_available: false,
            channel,
            repo,
            via: None,
            checked_at: None,
            error: Some(e),
            notice_enabled,
        },
    }
}

/// Launch notice: at most one network check per 24h (cached in `~/.bs/cache/update-check.json`),
/// at most one notice per 24h, silent on any error.
pub async fn startup_notice(cfg: &BsConfig, now: Option<u64>) -> Option<String> {
    if !update_notice_enabled(cfg) {
        return None;
    }
    let now = now.unwrap_or_else(now_ms);
    let channel = channel_of(cfg);
    let mut cache = read_cache();
    let stale = cache
        .as_ref()
        .is_none_or(|c| c.channel != channel || now.saturating_sub(c.checked_at) > CHECK_TTL_MS);

    if stale {
        match fetch_releases(4_000).await {
            Ok((releases, via)) => {
                let latest = pick_latest(&releases, channel).map(|r| r.version.clone());
                let mut next = cache.unwrap_or_default();
                next.checked_at = now;
                next.channel = channel;
                next.latest_version = latest;
                next.via = Some(via);
                write_cache(&next);
                cache = Some(next);
            }
            Err(_) => {
                let mut next = cache.unwrap_or_default();
                next.checked_at = now;
                next.channel = channel;
                write_cache(&next);
                return None;
            }
        }
    }

    let mut c = cache?;
    let latest = c.latest_version.clone()?;
    if compare_versions(&latest, VERSION) != Ordering::Greater {
        return None;
    }
    if let Some(na) = c.notified_at {
        if now.saturating_sub(na) < NOTICE_TTL_MS
            && c.notified_version.as_deref() == Some(latest.as_str())
        {
            return None;
        }
    }
    c.notified_at = Some(now);
    c.notified_version = Some(latest.clone());
    write_cache(&c);
    Some(format!(
        "{NAME} {latest} is available (you have {VERSION}) · run `{COMMAND} update`"
    ))
}

#[derive(Clone, Debug, Default)]
pub struct UpdateOptions {
    pub check: bool,
    pub json: bool,
    pub force: bool,
    pub version: Option<String>,
    pub channel: Option<Channel>,
}

pub async fn run_update(cfg: &BsConfig, opts: UpdateOptions) -> i32 {
    let channel = opts.channel.unwrap_or_else(|| channel_of(cfg));
    if opts.check {
        let st = check_status(cfg, channel).await;
        if opts.json {
            println!("{}", serde_json::to_string_pretty(&st).unwrap_or_default());
            return if st.error.is_some() { 1 } else { 0 };
        }
        if let Some(ref err) = st.error {
            println!("{NAME} v{} [{channel}]\nUpdate check failed: {err}", st.current_version);
            return 1;
        }
        if st.update_available {
            println!(
                "A new version of {NAME} is available: {} -> {} [{channel}]\nRun `{COMMAND} update` to install it.",
                st.current_version,
                st.latest_version.as_deref().unwrap_or("?")
            );
        } else {
            println!(
                "{NAME} v{} (latest: {}) [{channel}] · up to date",
                st.current_version,
                st.latest_version.as_deref().unwrap_or("none published")
            );
        }
        return 0;
    }

    let (releases, via) = match fetch_releases(10_000).await {
        Ok(r) => r,
        Err(e) => {
            eprintln!("update failed: {e}");
            return 1;
        }
    };

    let target = if let Some(ref want) = opts.version {
        let want_norm = want.strip_prefix('v').unwrap_or(want);
        releases.iter().find(|r| r.version == want_norm)
    } else {
        pick_latest(&releases, channel)
    };
    let Some(target) = target else {
        if let Some(ref v) = opts.version {
            println!("No release {v} in {}.", update_repo());
        } else {
            println!("No {channel} release published in {}.", update_repo());
        }
        return 1;
    };

    if compare_versions(&target.version, VERSION) != Ordering::Greater
        && !opts.force
        && opts.version.is_none()
    {
        println!(
            "Already up to date ({VERSION}, latest {channel}: {}).",
            target.version
        );
        return 0;
    }

    let candidates = expected_binary_asset_names(&target.version);
    let Some(bin_asset) = candidates
        .iter()
        .find(|n| target.assets.iter().any(|a| a.name == **n))
        .cloned()
    else {
        eprintln!(
            "release {} has no native binary asset for {}-{}\n{}",
            target.tag,
            env::consts::OS,
            env::consts::ARCH,
            reinstall_hint(&target.tag)
        );
        return 1;
    };

    let work_dir = env::temp_dir().join(format!("bscode-update-{}", uuid::Uuid::new_v4()));
    if let Err(e) = fs::create_dir_all(&work_dir) {
        eprintln!("update failed: mkdir {}: {e}", work_dir.display());
        return 1;
    }
    let _ = fs::set_permissions(&work_dir, fs::Permissions::from_mode(0o700));

    let res: Result<(), String> = async {
        let (sums_path, _) = download_asset(target, "SHA256SUMS", &work_dir, &via).await?;
        let sums_txt = fs::read_to_string(&sums_path).map_err(|e| e.to_string())?;
        let sums = parse_sums(&sums_txt);

        let (bin_path, _) = download_asset(target, &bin_asset, &work_dir, &via).await?;
        verify_sha256_sums(&sums, &bin_asset, &bin_path)?;

        let exe = env::current_exe().map_err(|e| format!("current_exe: {e}"))?;
        replace_binary_atomic(&bin_path, &exe)?;
        Ok(())
    }
    .await;

    let _ = fs::remove_dir_all(&work_dir);

    match res {
        Ok(()) => {
            if opts.json {
                println!(
                    "{}",
                    serde_json::json!({
                        "updated": true,
                        "from": VERSION,
                        "to": target.version,
                    })
                );
            } else {
                println!(
                    "{NAME} {VERSION} → {} · updated · https://github.com/{}/releases/tag/{}",
                    target.version,
                    update_repo(),
                    target.tag
                );
                let notes = changelog_between(&releases, VERSION, &target.version);
                if !notes.is_empty() {
                    println!("\nWhat's new\n\n{notes}");
                }
            }
            let mut cache = read_cache().unwrap_or_default();
            cache.checked_at = now_ms();
            cache.channel = channel;
            cache.latest_version = pick_latest(&releases, channel).map(|r| r.version.clone());
            cache.via = Some(via);
            write_cache(&cache);
            0
        }
        Err(e) => {
            eprintln!("update failed: {e}\n{}", reinstall_hint(&target.tag));
            1
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn mk_release(version: &str, prerelease: bool, draft: bool) -> Release {
        Release {
            tag: format!("v{version}"),
            version: version.to_string(),
            prerelease,
            draft,
            notes: String::new(),
            published: "2026-12-01T00:00:00Z".to_string(),
            assets: Vec::new(),
        }
    }

    #[test]
    fn semver_parsing_and_comparison() {
        assert_eq!(compare_versions("1.2.0", "2.0.0"), Ordering::Less);
        assert_eq!(compare_versions("v2.0.0", "2.0.0"), Ordering::Equal);
        assert_eq!(compare_versions("2.0.1", "2.0.0"), Ordering::Greater);
        assert_eq!(compare_versions("1.2.0-alpha.1", "1.2.0"), Ordering::Less);
        assert_eq!(compare_versions("1.2.0-1", "1.2.0-alpha"), Ordering::Less);
        assert_eq!(compare_versions("1.2.0-alpha.2", "1.2.0-alpha.10"), Ordering::Less);
        assert_eq!(compare_versions("1.2.0-alpha", "1.2.0-alpha.1"), Ordering::Less);
        assert_eq!(compare_versions("1.2.0+build.5", "1.2.0"), Ordering::Equal);
        assert_eq!(compare_versions("not-a-ver", "0.0.1"), Ordering::Less);
        assert!(parse_version("1.2.3-rc.1+meta").is_some());
        assert!(parse_version("1.2").is_none());
    }

    #[test]
    fn pick_latest_respects_channel_and_drafts() {
        let list = vec![
            mk_release("1.2.0", false, false),
            mk_release("2.0.0-beta.1", true, false),
            mk_release("2.1.0", false, true), // draft
            mk_release("1.9.0", false, false),
        ];
        assert_eq!(
            pick_latest(&list, Channel::Stable).map(|r| r.version.as_str()),
            Some("1.9.0")
        );
        assert_eq!(
            pick_latest(&list, Channel::Beta).map(|r| r.version.as_str()),
            Some("2.0.0-beta.1")
        );
    }

    #[test]
    fn reinstall_hint_formats_commands() {
        let h_latest = reinstall_hint("latest");
        assert!(h_latest.contains("/releases/latest/download/install.sh | sh"));
        assert!(!h_latest.contains("BSCODE_VERSION="));

        let h_tag = reinstall_hint("v2.0.0");
        assert!(h_tag.contains("/releases/download/v2.0.0/install.sh | BSCODE_VERSION=2.0.0 sh"));
        assert!(h_tag.contains("gh release download v2.0.0 -R "));
    }

    #[test]
    fn sums_verification_and_atomic_replace() {
        let dir = env::temp_dir().join(format!("bs-upd-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();

        let staged = dir.join("bscode-new");
        fs::write(&staged, b"new-binary-payload").unwrap();
        let target = dir.join("bscode");
        fs::write(&target, b"old-binary-payload").unwrap();

        let expected = sha256_bytes(b"new-binary-payload");
        let sums = parse_sums(&format!("{expected}  bscode-new\n"));
        assert!(verify_sha256_sums(&sums, "bscode-new", &staged).is_ok());

        replace_binary_atomic(&staged, &target).unwrap();
        assert_eq!(fs::read(&target).unwrap(), b"new-binary-payload");
        let mode = fs::metadata(&target).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o755);

        let _ = fs::remove_dir_all(&dir);
    }

    #[test]
    fn integrity_split_and_changelog() {
        let r1 = Release {
            notes: "- fix A\n\n### Integrity\n\n- hash1".into(),
            ..mk_release("1.1.0", false, false)
        };
        let r2 = Release {
            notes: "- feat B\n\n### Integrity\n\n- hash2".into(),
            ..mk_release("1.2.0", false, false)
        };
        let log = changelog_between(&[r1, r2], "1.0.0", "1.2.0");
        assert!(log.contains("## v1.2.0"));
        assert!(log.contains("## v1.1.0"));
        assert!(!log.contains("hash1"));
        assert!(log.contains("hash2"));
    }
}
