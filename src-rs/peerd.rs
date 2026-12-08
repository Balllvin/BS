use crate::brand::{COMMAND, VERSION};
use crate::config::{all_keys, ensure_home, load_config, paths, write_atomic, write_json_atomic};
use crate::llm::{cert_fingerprint_hex, ensure_crypto_provider};
use crate::sessions::{
    custom_titles, is_temp_project_key, project_key, read_header_fast, rename_session,
    rewrite_session_header_cwd, sessions_root,
};
use bytes::Bytes;
use http::{Request, Response, StatusCode};
use http_body_util::{BodyExt, Full, StreamBody};
use hyper::body::{Frame, Incoming};
use hyper::service::service_fn;
use hyper_util::client::legacy::Client;
use hyper_util::client::legacy::connect::HttpConnector;
use hyper_util::rt::{TokioExecutor, TokioIo};
use hyper_util::server::conn::auto::Builder as ServerBuilder;
use rand::RngCore;
use rustls::ServerConfig;
use rustls::pki_types::{CertificateDer, PrivateKeyDer, PrivatePkcs8KeyDer};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::collections::{BTreeMap, BTreeSet, HashMap};
use std::fs;
use std::net::SocketAddr;
use std::path::{Path, PathBuf};
use std::sync::{Arc, OnceLock};
use std::time::{Duration, Instant, UNIX_EPOCH};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::{RwLock, mpsc};
use tokio_rustls::TlsAcceptor;

pub const DEFAULT_PEERD_PORT: u16 = 7473;
const DEFAULT_SCAN_PORTS: &[u16] = &[8080, 11434, 1234, 8000];

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PeerClientCred {
    pub token: String,
    pub fingerprint: String,
    pub url: String,
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct PeerTokenStore {
    #[serde(default)]
    pub server_token: String,
    #[serde(default)]
    pub fingerprint: String,
    #[serde(default)]
    pub peers: BTreeMap<String, PeerClientCred>,
}

pub fn load_token_store() -> PeerTokenStore {
    let p = paths();
    fs::read_to_string(&p.peer_tokens)
        .ok()
        .and_then(|s| serde_json::from_str(&s).ok())
        .unwrap_or_default()
}

pub fn save_token_store(store: &PeerTokenStore) -> Result<(), String> {
    write_json_atomic(&paths().peer_tokens, store, 0o600)
}

pub fn ensure_server_credentials() -> Result<(String, CertificateDer<'static>, PrivateKeyDer<'static>, String), String> {
    ensure_home();
    let p = paths();
    let mut store = load_token_store();
    if store.server_token.len() < 32 {
        let mut raw = [0u8; 32];
        rand::thread_rng().fill_bytes(&mut raw);
        let mut hex = String::with_capacity(64);
        for b in raw {
            use std::fmt::Write;
            let _ = write!(&mut hex, "{b:02x}");
        }
        store.server_token = hex;
    }

    if p.peerd_cert.exists() && p.peerd_key.exists() {
        if let (Ok(cert_pem), Ok(key_pem)) = (fs::read(&p.peerd_cert), fs::read(&p.peerd_key)) {
            let mut cr = std::io::BufReader::new(cert_pem.as_slice());
            let mut kr = std::io::BufReader::new(key_pem.as_slice());
            if let Ok(certs) = rustls_pemfile::certs(&mut cr).collect::<Result<Vec<_>, _>>() {
                if let Some(cert) = certs.into_iter().next() {
                    if let Ok(Some(key)) = rustls_pemfile::private_key(&mut kr) {
                        let fp = cert_fingerprint_hex(cert.as_ref());
                        if store.fingerprint != fp {
                            store.fingerprint = fp.clone();
                            let _ = save_token_store(&store);
                        }
                        return Ok((store.server_token, cert, key, fp));
                    }
                }
            }
        }
    }

    let mut sans = vec!["localhost".to_string(), "127.0.0.1".to_string()];
    let hn = whoami::fallible::hostname().unwrap_or_else(|_| "bscode-peer".to_string());
    if !hn.is_empty() {
        sans.push(hn.clone());
        sans.push(format!("{hn}.local"));
    }
    let ck = rcgen::generate_simple_self_signed(sans).map_err(|e| format!("cert gen failed: {e}"))?;
    let cert_pem = ck.cert.pem();
    let key_pem = ck.key_pair.serialize_pem();
    let cert_der = ck.cert.der().clone();
    let key_der = PrivateKeyDer::Pkcs8(PrivatePkcs8KeyDer::from(ck.key_pair.serialize_der()));
    let fp = cert_fingerprint_hex(cert_der.as_ref());

    write_atomic(&p.peerd_cert, cert_pem.as_bytes(), 0o600)?;
    write_atomic(&p.peerd_key, key_pem.as_bytes(), 0o600)?;
    store.fingerprint = fp.clone();
    save_token_store(&store)?;
    Ok((store.server_token, cert_der, key_der, fp))
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(rename_all = "camelCase")]
pub struct LiveServerInfo {
    pub port: u16,
    pub models: Vec<String>,
}

struct DaemonState {
    token: String,
    fingerprint: String,
    started_at: Instant,
    local_http: Client<HttpConnector, Incoming>,
    cached_servers: RwLock<(Instant, Vec<LiveServerInfo>)>,
    allowed_ports: RwLock<BTreeSet<u16>>,
    static_ports: BTreeSet<u16>,
}

async fn scan_local_servers() -> Vec<LiveServerInfo> {
    let mut ports: BTreeSet<u16> = DEFAULT_SCAN_PORTS.iter().copied().collect();
    let cfg = load_config();
    for (_name, pc) in &cfg.providers {
        if pc.ssh_tunnel.is_some() {
            continue;
        }
        if let Ok(u) = url::Url::parse(&pc.base_url) {
            if matches!(u.host_str(), Some("127.0.0.1" | "localhost")) {
                if let Some(port) = u.port_or_known_default() {
                    ports.insert(port);
                }
            }
        }
    }

    let mut futs = Vec::new();
    for port in ports {
        futs.push(tokio::spawn(async move {
            let addr: SocketAddr = ([127, 0, 0, 1], port).into();
            let Ok(Ok(_)) = tokio::time::timeout(Duration::from_millis(250), TcpStream::connect(addr)).await else {
                return None;
            };
            let url = format!("http://127.0.0.1:{port}/v1/models");
            let models = if let Ok(text) = crate::llm::http_get_text(&url, None, 1000).await {
                if let Ok(v) = serde_json::from_str::<Value>(&text) {
                    v.get("data")
                        .and_then(|d| d.as_array())
                        .map(|arr| {
                            arr.iter()
                                .filter_map(|x| x.get("id").and_then(|s| s.as_str()).map(str::to_string))
                                .collect::<Vec<_>>()
                        })
                        .unwrap_or_default()
                } else {
                    Vec::new()
                }
            } else {
                Vec::new()
            };
            Some(LiveServerInfo { port, models })
        }));
    }

    let mut out = Vec::new();
    for f in futs {
        if let Ok(Some(info)) = f.await {
            if !info.models.is_empty() {
                out.push(info);
            }
        }
    }
    out
}

async fn live_servers_cached(state: &Arc<DaemonState>) -> Vec<LiveServerInfo> {
    {
        let r = state.cached_servers.read().await;
        if r.0.elapsed() < Duration::from_secs(5) && !r.1.is_empty() {
            return r.1.clone();
        }
    }
    let found = scan_local_servers().await;
    {
        let mut ap = state.allowed_ports.write().await;
        ap.clear();
        for &p in &state.static_ports {
            ap.insert(p);
        }
        for s in &found {
            ap.insert(s.port);
        }
        let cfg = load_config();
        for pc in cfg.providers.values() {
            if pc.ssh_tunnel.is_none() {
                if let Ok(u) = url::Url::parse(&pc.base_url) {
                    if matches!(u.host_str(), Some("127.0.0.1" | "localhost")) {
                        if let Some(p) = u.port_or_known_default() {
                            ap.insert(p);
                        }
                    }
                }
            }
        }
    }
    let mut w = state.cached_servers.write().await;
    *w = (Instant::now(), found.clone());
    found
}

fn authorized(req: &Request<Incoming>, expected: &str) -> bool {
    if expected.is_empty() {
        return false;
    }
    let Some(val) = req.headers().get("authorization").and_then(|h| h.to_str().ok()) else {
        return false;
    };
    let Some(tok) = val.strip_prefix("Bearer ") else {
        return false;
    };
    let a = tok.trim().as_bytes();
    let b = expected.as_bytes();
    let mut diff = a.len() ^ b.len();
    for (x, y) in a.iter().zip(b.iter()) {
        diff |= (*x ^ *y) as usize;
    }
    diff == 0
}

type BoxBody = http_body_util::combinators::BoxBody<Bytes, hyper::Error>;

fn full_json(status: StatusCode, val: Value) -> Response<BoxBody> {
    let bytes = serde_json::to_vec(&val).unwrap_or_else(|_| b"{}".to_vec());
    Response::builder()
        .status(status)
        .header("content-type", "application/json")
        .body(Full::new(Bytes::from(bytes)).map_err(|e| match e {}).boxed())
        .unwrap()
}

fn full_bytes(status: StatusCode, bytes: Vec<u8>) -> Response<BoxBody> {
    Response::builder()
        .status(status)
        .header("content-type", "application/octet-stream")
        .body(Full::new(Bytes::from(bytes)).map_err(|e| match e {}).boxed())
        .unwrap()
}

async fn read_limited_body(body: Incoming, limit: usize) -> Result<Bytes, Response<BoxBody>> {
    match http_body_util::Limited::new(body, limit).collect().await {
        Ok(c) => Ok(c.to_bytes()),
        Err(e) if e.is::<http_body_util::LengthLimitError>() => Err(full_json(
            StatusCode::PAYLOAD_TOO_LARGE,
            json!({ "error": format!("request body exceeds {limit} bytes") }),
        )),
        Err(_) => Err(full_json(
            StatusCode::BAD_REQUEST,
            json!({ "error": "read body failed" }),
        )),
    }
}

fn safe_rel_parts(rel: &str) -> Option<(&str, &str, &str)> {
    let parts: Vec<&str> = rel.split('/').collect();
    if parts.len() != 3 {
        return None;
    }
    let (proj, sid, fname) = (parts[0], parts[1], parts[2]);
    if proj.is_empty() || proj.starts_with('.') || proj.contains('\\') || proj.contains('\0') {
        return None;
    }
    if sid.is_empty() || !sid.chars().all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '-') {
        return None;
    }
    let valid_fname = fname == "session.jsonl"
        || fname == "session.jsonl.zstd"
        || (fname.starts_with("session.v") && (fname.ends_with(".jsonl") || fname.ends_with(".jsonl.zstd")));
    if !valid_fname {
        return None;
    }
    Some((proj, sid, fname))
}

#[derive(Deserialize)]
#[serde(rename_all = "camelCase")]
struct InvReq {
    #[serde(default)]
    since_ms: u64,
    #[serde(default)]
    limit: usize,
    #[serde(default)]
    include_tmp: bool,
    #[serde(default)]
    session_id: String,
    #[serde(default)]
    remote_cwd: String,
    #[serde(default)]
    remote_proj: String,
}

#[derive(Clone)]
struct CachedHeaderInfo {
    mtime_ms: u64,
    size: u64,
    id: String,
    cwd: String,
    is_subagent: bool,
}

fn cached_session_header(full: &Path, mtime_ms: u64, size: u64) -> Option<(String, String, bool)> {
    static CACHE: OnceLock<std::sync::Mutex<HashMap<PathBuf, CachedHeaderInfo>>> = OnceLock::new();
    let mutex = CACHE.get_or_init(|| std::sync::Mutex::new(HashMap::new()));
    if let Ok(guard) = mutex.lock() {
        if let Some(hit) = guard.get(full) {
            if hit.mtime_ms == mtime_ms && hit.size == size {
                return Some((hit.id.clone(), hit.cwd.clone(), hit.is_subagent));
            }
        }
    }
    let h = read_header_fast(full)?;
    let id = h.get("id").and_then(|s| s.as_str())?.to_string();
    let is_subagent = h.get("origin").and_then(|s| s.as_str()) == Some("subagent") || h.get("parentSession").is_some();
    let cwd = h.get("cwd").and_then(|s| s.as_str()).unwrap_or("").to_string();
    if let Ok(mut guard) = mutex.lock() {
        guard.insert(
            full.to_path_buf(),
            CachedHeaderInfo { mtime_ms, size, id: id.clone(), cwd: cwd.clone(), is_subagent },
        );
    }
    Some((id, cwd, is_subagent))
}

fn build_inventory(req: InvReq) -> Value {
    let root = sessions_root();
    let home = dirs::home_dir()
        .map(|p| p.to_string_lossy().to_string())
        .unwrap_or_default();
    let mut candidates: Vec<(u64, u64, String, String, String, PathBuf)> = Vec::new();
    if let Ok(projs) = fs::read_dir(&root) {
        for pe in projs.flatten() {
            let proj = pe.file_name().to_string_lossy().to_string();
            if proj.starts_with('.') {
                continue;
            }
            if !req.remote_proj.is_empty() && proj != req.remote_proj {
                continue;
            }
            if !req.include_tmp && is_temp_project_key(&proj) {
                continue;
            }
            let pdir = pe.path();
            let Ok(sids) = fs::read_dir(&pdir) else { continue };
            for se in sids.flatten() {
                let sid = se.file_name().to_string_lossy().to_string();
                if sid.starts_with('.') {
                    continue;
                }
                if !req.session_id.is_empty() && sid != req.session_id && !sid.starts_with(&req.session_id) {
                    continue;
                }
                let sdir = se.path();
                if !sdir.is_dir() {
                    continue;
                }
                let Ok(files) = fs::read_dir(&sdir) else { continue };
                let mut best: Option<(u32, String, PathBuf)> = None;
                for fe in files.flatten() {
                    let fn_str = fe.file_name().to_string_lossy().to_string();
                    let ver = if fn_str == "session.jsonl" || fn_str == "session.jsonl.zstd" {
                        Some(0)
                    } else if let Some(rest) = fn_str.strip_prefix("session.v") {
                        rest.split('.').next().and_then(|n| n.parse::<u32>().ok())
                    } else {
                        None
                    };
                    if let Some(v) = ver {
                        if best.as_ref().is_none_or(|b| v > b.0) {
                            best = Some((v, fn_str, fe.path()));
                        }
                    }
                }
                let Some((_, fname, full)) = best else { continue };
                let Ok(meta) = fs::metadata(&full) else { continue };
                let mtime_ms = meta
                    .modified()
                    .ok()
                    .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
                    .map(|d| d.as_millis() as u64)
                    .unwrap_or(0);
                if req.since_ms > 0 && mtime_ms < req.since_ms {
                    continue;
                }
                candidates.push((mtime_ms, meta.len(), proj.clone(), sid, fname, full));
            }
        }
    }
    candidates.sort_by(|a, b| b.0.cmp(&a.0));

    let norm_target = if req.remote_cwd.is_empty() {
        None
    } else {
        Some(PathBuf::from(&req.remote_cwd))
    };
    let limit = if req.limit == 0 { 250 } else { req.limit };
    let mut items = Vec::new();
    for (mtime_ms, sz, proj, sid, fname, full) in candidates {
        let Some((id, cwd, is_subagent)) = cached_session_header(&full, mtime_ms, sz) else { continue };
        if is_subagent {
            continue;
        }
        if let Some(ref tc) = norm_target {
            if cwd.is_empty() || Path::new(&cwd) != tc.as_path() {
                continue;
            }
        }
        items.push(json!({
            "id": id,
            "proj": proj,
            "fileName": fname,
            "fileRel": format!("{proj}/{sid}/{fname}"),
            "cwd": cwd,
            "mtimeMs": mtime_ms,
            "size": sz,
        }));
        if items.len() >= limit {
            break;
        }
    }
    json!({
        "home": home,
        "items": items,
        "titles": custom_titles(),
    })
}

fn handle_pull_batch(body: &[u8]) -> Result<Vec<u8>, String> {
    let v: Value = serde_json::from_slice(body).map_err(|e| e.to_string())?;
    let files = v
        .get("files")
        .and_then(|x| x.as_array())
        .ok_or_else(|| "missing files array".to_string())?;
    let root = sessions_root();
    let mut out = Vec::with_capacity(64 * 1024);
    for entry in files {
        let Some(rel) = entry.as_str() else { continue };
        let Some((proj, sid, fname)) = safe_rel_parts(rel) else { continue };
        let full = root.join(proj).join(sid).join(fname);
        let Ok(raw) = fs::read(&full) else { continue };
        let mtime_ms = fs::metadata(&full)
            .ok()
            .and_then(|m| m.modified().ok())
            .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        let rel_bytes = rel.as_bytes();
        out.extend_from_slice(&(rel_bytes.len() as u32).to_le_bytes());
        out.extend_from_slice(rel_bytes);
        out.extend_from_slice(&(raw.len() as u64).to_le_bytes());
        out.extend_from_slice(&mtime_ms.to_le_bytes());
        out.extend_from_slice(&raw);
    }
    Ok(out)
}

fn handle_push_batch(body: &[u8]) -> Result<Value, String> {
    let v: Value = serde_json::from_slice(body).map_err(|e| e.to_string())?;
    let entries = v
        .get("entries")
        .and_then(|x| x.as_array())
        .ok_or_else(|| "missing entries array".to_string())?;
    let root = sessions_root();
    let mut pushed = 0usize;
    for ent in entries {
        let Some(rel) = ent.get("fileRel").and_then(|x| x.as_str()) else { continue };
        let Some((proj, sid, fname)) = safe_rel_parts(rel) else { continue };
        let Some(b64) = ent.get("dataB64").and_then(|x| x.as_str()) else { continue };
        let Ok(raw) = base64::Engine::decode(&base64::engine::general_purpose::STANDARD, b64) else {
            continue;
        };
        let cwd = ent.get("cwd").and_then(|x| x.as_str()).unwrap_or("");
        let mtime_ms = ent.get("mtimeMs").and_then(|x| x.as_u64()).unwrap_or(0);
        let dest_proj = if !cwd.is_empty() { project_key(cwd) } else { proj.to_string() };
        if !crate::peers::is_safe_session_segment(&dest_proj) {
            continue;
        }
        let dest_dir = root.join(&dest_proj).join(sid);
        let dest_file = dest_dir.join(fname);
        let bytes = if !cwd.is_empty() {
            rewrite_session_header_cwd(&raw, cwd).unwrap_or(raw)
        } else {
            raw
        };
        write_atomic(&dest_file, &bytes, 0o600)?;
        if mtime_ms > 0 {
            let secs = (mtime_ms / 1000) as libc::time_t;
            let nsecs = ((mtime_ms % 1000) * 1_000_000) as libc::c_long;
            let ts = [
                libc::timespec { tv_sec: secs, tv_nsec: nsecs },
                libc::timespec { tv_sec: secs, tv_nsec: nsecs },
            ];
            if let Ok(cpath) = std::ffi::CString::new(dest_file.to_string_lossy().as_bytes()) {
                unsafe { libc::utimensat(libc::AT_FDCWD, cpath.as_ptr(), ts.as_ptr(), 0); }
            }
        }
        pushed += 1;
    }
    let mut titles_merged = 0usize;
    if let Some(titles) = v.get("titles").and_then(|x| x.as_object()) {
        let existing = custom_titles();
        for (sid, title_val) in titles {
            if let Some(title) = title_val.as_str() {
                if !title.is_empty() && !existing.contains_key(sid) {
                    if rename_session(sid, title).is_ok() {
                        titles_merged += 1;
                    }
                }
            }
        }
    }
    Ok(json!({ "pushed": pushed, "titlesMerged": titles_merged }))
}

fn handle_export_config(with_keys: bool) -> Value {
    let cfg = load_config();
    let mut providers = serde_json::Map::new();
    for (name, pc) in &cfg.providers {
        if pc.ssh_tunnel.is_some() {
            continue;
        }
        let mut pval = serde_json::to_value(pc).unwrap_or(Value::Null);
        if let Some(hdrs) = pval.get_mut("headers").and_then(|h| h.as_object_mut()) {
            for (_, v) in hdrs.iter_mut() {
                *v = Value::String("••••".into());
            }
        }
        providers.insert(name.clone(), pval);
    }
    let keys = if with_keys {
        all_keys(&cfg)
    } else {
        BTreeMap::new()
    };
    json!({
        "providers": providers,
        "openrouterModels": cfg.openrouter_models,
        "keys": keys,
    })
}

async fn handle_request(req: Request<Incoming>, state: Arc<DaemonState>) -> Result<Response<BoxBody>, std::convert::Infallible> {
    if !authorized(&req, &state.token) {
        return Ok(full_json(StatusCode::UNAUTHORIZED, json!({ "error": "unauthorized" })));
    }
    let path = req.uri().path().to_string();
    let query = req.uri().query().map(|q| format!("?{q}")).unwrap_or_default();

    if path == "/v1/status" && req.method() == http::Method::GET {
        let servers = live_servers_cached(&state).await;
        let home = dirs::home_dir().map(|p| p.to_string_lossy().to_string()).unwrap_or_default();
        return Ok(full_json(
            StatusCode::OK,
            json!({
                "ok": true,
                "os": std::env::consts::OS,
                "arch": std::env::consts::ARCH,
                "version": VERSION,
                "home": home,
                "fingerprint": state.fingerprint,
                "uptimeSec": state.started_at.elapsed().as_secs(),
                "servers": servers,
            }),
        ));
    }

    if let Some(rest) = path.strip_prefix("/v1/proxy/") {
        let (port_str, upstream_path) = match rest.split_once('/') {
            Some((p, up)) => (p, format!("/{up}{query}")),
            None => (rest, format!("/{query}")),
        };
        let Ok(port) = port_str.parse::<u16>() else {
            return Ok(full_json(StatusCode::BAD_REQUEST, json!({ "error": "invalid port" })));
        };
        let _ = live_servers_cached(&state).await;
        let allowed = state.allowed_ports.read().await.contains(&port);
        if !allowed {
            return Ok(full_json(
                StatusCode::FORBIDDEN,
                json!({ "error": format!("port {port} is not an allowlisted local model server") }),
            ));
        }

        let target_uri: http::Uri = match format!("http://127.0.0.1:{port}{upstream_path}").parse() {
            Ok(u) => u,
            Err(e) => return Ok(full_json(StatusCode::BAD_REQUEST, json!({ "error": e.to_string() }))),
        };
        let (mut parts, body) = req.into_parts();
        parts.uri = target_uri;
        parts.headers.remove("authorization");
        parts.headers.remove("host");
        let fwd_req = Request::from_parts(parts, body);

        match state.local_http.request(fwd_req).await {
            Ok(up_res) => {
                let status = up_res.status();
                let headers = up_res.headers().clone();
                let mut incoming = up_res.into_body();
                let (tx, rx) = mpsc::channel::<Result<Frame<Bytes>, hyper::Error>>(32);
                tokio::spawn(async move {
                    while let Some(frame_res) = incoming.frame().await {
                        if tx.send(frame_res).await.is_err() {
                            break;
                        }
                    }
                });
                let stream = tokio_stream_from_rx(rx);
                let mut builder = Response::builder().status(status);
                for (k, v) in &headers {
                    if k != "transfer-encoding" {
                        builder = builder.header(k, v);
                    }
                }
                return Ok(builder.body(StreamBody::new(stream).boxed()).unwrap());
            }
            Err(e) => {
                return Ok(full_json(
                    StatusCode::BAD_GATEWAY,
                    json!({ "error": format!("upstream 127.0.0.1:{port}: {e}") }),
                ));
            }
        }
    }

    if path == "/v1/sessions/inventory" && req.method() == http::Method::POST {
        let bytes = match read_limited_body(req.into_body(), 1024 * 1024).await {
            Ok(b) => b,
            Err(resp) => return Ok(resp),
        };
        let inv_req: InvReq = serde_json::from_slice(&bytes).unwrap_or(InvReq {
            since_ms: 0,
            limit: 250,
            include_tmp: false,
            session_id: String::new(),
            remote_cwd: String::new(),
            remote_proj: String::new(),
        });
        let resp = tokio::task::spawn_blocking(move || build_inventory(inv_req))
            .await
            .unwrap_or_else(|e| json!({ "error": e.to_string() }));
        return Ok(full_json(StatusCode::OK, resp));
    }

    if path == "/v1/sessions/pull" && req.method() == http::Method::POST {
        let bytes = match read_limited_body(req.into_body(), 1024 * 1024).await {
            Ok(b) => b,
            Err(resp) => return Ok(resp),
        };
        let res = tokio::task::spawn_blocking(move || handle_pull_batch(&bytes)).await;
        return Ok(match res {
            Ok(Ok(buf)) => full_bytes(StatusCode::OK, buf),
            Ok(Err(e)) => full_json(StatusCode::BAD_REQUEST, json!({ "error": e })),
            Err(e) => full_json(StatusCode::INTERNAL_SERVER_ERROR, json!({ "error": e.to_string() })),
        });
    }

    if path == "/v1/sessions/push" && req.method() == http::Method::POST {
        let bytes = match read_limited_body(req.into_body(), 64 * 1024 * 1024).await {
            Ok(b) => b,
            Err(resp) => return Ok(resp),
        };
        let res = tokio::task::spawn_blocking(move || handle_push_batch(&bytes)).await;
        return Ok(match res {
            Ok(Ok(val)) => full_json(StatusCode::OK, val),
            Ok(Err(e)) => full_json(StatusCode::BAD_REQUEST, json!({ "error": e })),
            Err(e) => full_json(StatusCode::INTERNAL_SERVER_ERROR, json!({ "error": e.to_string() })),
        });
    }

    if path == "/v1/import" && req.method() == http::Method::POST {
        let bytes = match read_limited_body(req.into_body(), 64 * 1024).await {
            Ok(b) => b,
            Err(resp) => return Ok(resp),
        };
        let with_keys = serde_json::from_slice::<Value>(&bytes)
            .ok()
            .and_then(|v| v.get("withKeys").and_then(|b| b.as_bool()))
            .unwrap_or(false);
        let servers = live_servers_cached(&state).await;
        let mut val = handle_export_config(with_keys);
        if let Some(obj) = val.as_object_mut() {
            obj.insert("servers".into(), serde_json::to_value(&servers).unwrap_or(json!([])));
        }
        return Ok(full_json(StatusCode::OK, val));
    }

    Ok(full_json(StatusCode::NOT_FOUND, json!({ "error": "not found" })))
}

struct RxStream<T>(mpsc::Receiver<T>);
impl<T> futures_util::Stream for RxStream<T> {
    type Item = T;
    fn poll_next(
        mut self: std::pin::Pin<&mut Self>,
        cx: &mut std::task::Context<'_>,
    ) -> std::task::Poll<Option<Self::Item>> {
        self.0.poll_recv(cx)
    }
}
fn tokio_stream_from_rx<T>(rx: mpsc::Receiver<T>) -> RxStream<T> {
    RxStream(rx)
}

pub async fn run_peerd(bind: &str) -> Result<(), String> {
    let listener = TcpListener::bind(bind)
        .await
        .map_err(|e| format!("bind {bind}: {e}"))?;
    let local_addr = listener.local_addr().map_err(|e| e.to_string())?;
    run_peerd_on_listener(listener, &[], Some(local_addr)).await
}

pub async fn run_peerd_on_listener(
    listener: TcpListener,
    extra_allowed_ports: &[u16],
    announce_addr: Option<SocketAddr>,
) -> Result<(), String> {
    ensure_crypto_provider();
    let (token, cert, key, fp) = ensure_server_credentials()?;
    let tls_cfg = ServerConfig::builder()
        .with_no_client_auth()
        .with_single_cert(vec![cert], key)
        .map_err(|e| format!("TLS config failed: {e}"))?;
    let acceptor = TlsAcceptor::from(Arc::new(tls_cfg));

    let mut conn = HttpConnector::new();
    conn.set_nodelay(true);
    let local_http = Client::builder(TokioExecutor::new())
        .pool_idle_timeout(Duration::from_secs(60))
        .build(conn);

    let mut initial_ports = BTreeSet::new();
    for &p in extra_allowed_ports {
        initial_ports.insert(p);
    }

    let state = Arc::new(DaemonState {
        token,
        fingerprint: fp.clone(),
        started_at: Instant::now(),
        local_http,
        cached_servers: RwLock::new((Instant::now(), Vec::new())),
        allowed_ports: RwLock::new(initial_ports.clone()),
        static_ports: initial_ports,
    });
    if !extra_allowed_ports.is_empty() {
        let mut ap = state.allowed_ports.write().await;
        for &p in extra_allowed_ports {
            ap.insert(p);
        }
    } else {
        let _ = live_servers_cached(&state).await;
    }

    if let Some(addr) = announce_addr {
        eprintln!("bscode peerd v{VERSION} listening on https://{addr} · fingerprint {fp}");
    }

    loop {
        let Ok((tcp, _peer)) = listener.accept().await else { continue };
        let _ = tcp.set_nodelay(true);
        let acceptor = acceptor.clone();
        let st = state.clone();
        let extra = extra_allowed_ports.to_vec();
        tokio::spawn(async move {
            let Ok(tls) = acceptor.accept(tcp).await else { return };
            if !extra.is_empty() {
                let mut ap = st.allowed_ports.write().await;
                for p in extra {
                    ap.insert(p);
                }
            }
            let io = TokioIo::new(tls);
            let svc = service_fn(move |req| handle_request(req, st.clone()));
            let _ = ServerBuilder::new(TokioExecutor::new()).serve_connection(io, svc).await;
        });
    }
}

pub fn install_daemon_service(port: u16) -> Result<String, String> {
    let exe = std::env::current_exe().map_err(|e| format!("current_exe: {e}"))?;
    let exe_str = exe.to_string_lossy();
    let bind = format!("0.0.0.0:{port}");
    if cfg!(target_os = "macos") {
        let dir = dirs::home_dir()
            .ok_or("no home dir")?
            .join("Library/LaunchAgents");
        fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
        let plist_path = dir.join("com.bscode.peerd.plist");
        let log_dir = paths().logs;
        let _ = fs::create_dir_all(&log_dir);
        let log_out = log_dir.join("peerd.log");
        let plist = format!(
            r#"<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
  <key>Label</key><string>com.bscode.peerd</string>
  <key>ProgramArguments</key>
  <array>
    <string>{exe_str}</string>
    <string>peerd</string>
    <string>--bind</string>
    <string>{bind}</string>
  </array>
  <key>RunAtLoad</key><true/>
  <key>KeepAlive</key><true/>
  <key>StandardOutPath</key><string>{}</string>
  <key>StandardErrorPath</key><string>{}</string>
</dict>
</plist>
"#,
            log_out.display(),
            log_out.display()
        );
        fs::write(&plist_path, plist).map_err(|e| e.to_string())?;
        let _ = std::process::Command::new("launchctl")
            .args(["unload", "-w"])
            .arg(&plist_path)
            .output();
        let out = std::process::Command::new("launchctl")
            .args(["load", "-w"])
            .arg(&plist_path)
            .output()
            .map_err(|e| e.to_string())?;
        if !out.status.success() {
            return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
        }
        Ok(format!("installed and started launchd agent {}", plist_path.display()))
    } else {
        let dir = dirs::home_dir()
            .ok_or("no home dir")?
            .join(".config/systemd/user");
        fs::create_dir_all(&dir).map_err(|e| e.to_string())?;
        let unit_path = dir.join("bscode-peerd.service");
        let unit = format!(
            "[Unit]\nDescription={COMMAND} peer mesh daemon\nAfter=network-online.target\n\n[Service]\nExecStart={exe_str} peerd --bind {bind}\nRestart=always\nRestartSec=2\n\n[Install]\nWantedBy=default.target\n"
        );
        fs::write(&unit_path, unit).map_err(|e| e.to_string())?;
        let _ = std::process::Command::new("systemctl")
            .args(["--user", "daemon-reload"])
            .output();
        let out = std::process::Command::new("systemctl")
            .args(["--user", "enable", "--now", "bscode-peerd.service"])
            .output()
            .map_err(|e| e.to_string())?;
        if !out.status.success() {
            return Err(String::from_utf8_lossy(&out.stderr).trim().to_string());
        }
        Ok(format!("installed and started systemd user unit {}", unit_path.display()))
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::llm::{http_get_bytes_with, http_post_json_with, pinned_client};
    use crate::sessions::create_session_file;
    use tokio::io::AsyncWriteExt;

    #[tokio::test]
    async fn loopback_peerd_pinned_tls_status_proxy_and_sync() {
        let _env_guard = crate::TEST_ENV_LOCK.lock().await;
        let tmp = std::env::temp_dir().join(format!("bs-peerd-test-{}", uuid::Uuid::new_v4()));
        let bs_home = tmp.join("bs-home");
        let sess_store = tmp.join("sessions");
        fs::create_dir_all(&bs_home).unwrap();
        fs::create_dir_all(&sess_store).unwrap();
        let prev_home = std::env::var("BS_HOME").ok();
        let prev_store = std::env::var("BS_SESSION_STORE").ok();
        unsafe {
            std::env::set_var("BS_HOME", &bs_home);
            std::env::set_var("BS_SESSION_STORE", &sess_store);
        }

        // 1. Mock local upstream HTTP server (simulating a local OpenAI-compatible server)
        let mock_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let mock_port = mock_listener.local_addr().unwrap().port();
        let mock_task = tokio::spawn(async move {
            while let Ok((mut sock, _)) = mock_listener.accept().await {
                tokio::spawn(async move {
                    let mut buf = [0u8; 2048];
                    let _ = tokio::io::AsyncReadExt::read(&mut sock, &mut buf).await;
                    let body = "data: {\"choices\":[{\"delta\":{\"content\":\"OK_FROM_PROXY\"}}]}\n\ndata: [DONE]\n\n";
                    let resp = format!(
                        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{}",
                        body.len(),
                        body
                    );
                    let _ = sock.write_all(resp.as_bytes()).await;
                });
            }
        });

        // 2. Create one local DSH v4 zstd session
        let sid = uuid::Uuid::new_v4().to_string();
        let proj_cwd = "/tmp/peerd-demo";
        create_session_file(&sid, proj_cwd, "local-llm", "demo-model", "danger-full-access", "never").unwrap();

        // 3. Start peerd on ephemeral loopback TLS port
        let (tok, _, _, fp) = ensure_server_credentials().unwrap();
        let peerd_listener = TcpListener::bind("127.0.0.1:0").await.unwrap();
        let peerd_port = peerd_listener.local_addr().unwrap().port();
        let peerd_task = tokio::spawn(async move {
            let _ = run_peerd_on_listener(peerd_listener, &[mock_port], None).await;
        });

        tokio::time::sleep(Duration::from_millis(30)).await;

        let client = pinned_client(&fp);
        let auth = format!("Bearer {tok}");

        // Status OK with valid token + pin
        let (st, bytes) = http_get_bytes_with(
            &client,
            &format!("https://127.0.0.1:{peerd_port}/v1/status"),
            &[("authorization", &auth)],
            3000,
        )
        .await
        .unwrap();
        assert_eq!(st, StatusCode::OK);
        let sv: Value = serde_json::from_slice(&bytes).unwrap();
        assert_eq!(sv["fingerprint"], Value::String(fp.clone()));

        // Unauthorized with bad token
        let (st_bad, _) = http_get_bytes_with(
            &client,
            &format!("https://127.0.0.1:{peerd_port}/v1/status"),
            &[("authorization", "Bearer wrong-token")],
            3000,
        )
        .await
        .unwrap();
        assert_eq!(st_bad, StatusCode::UNAUTHORIZED);

        // TLS fails on wrong fingerprint
        let bad_client = pinned_client(&"0".repeat(64));
        let bad_res = http_get_bytes_with(
            &bad_client,
            &format!("https://127.0.0.1:{peerd_port}/v1/status"),
            &[("authorization", &auth)],
            3000,
        )
        .await;
        assert!(bad_res.is_err());

        // Proxy SSE streaming to mock port works end-to-end
        let req = Request::builder()
            .method(http::Method::POST)
            .uri(format!("https://127.0.0.1:{peerd_port}/v1/proxy/{mock_port}/v1/chat/completions"))
            .header("authorization", &auth)
            .header("content-type", "application/json")
            .body(Full::new(Bytes::from_static(b"{\"model\":\"demo-model\"}")))
            .unwrap();
        let pres = client.request(req).await.unwrap();
        assert_eq!(pres.status(), StatusCode::OK);
        let pbody = String::from_utf8_lossy(&pres.into_body().collect().await.unwrap().to_bytes()).to_string();
        assert!(pbody.contains("OK_FROM_PROXY"));

        // Inventory returns the created session cleanly
        let (ist, inv) = http_post_json_with(
            &client,
            &format!("https://127.0.0.1:{peerd_port}/v1/sessions/inventory"),
            &[("authorization", &auth)],
            &json!({ "includeTmp": true, "limit": 50 }),
            3000,
        )
        .await
        .unwrap();
        assert_eq!(ist, StatusCode::OK);
        assert!(inv["items"].as_array().unwrap().iter().any(|x| x["id"] == sid));

        // Oversized /v1/import body returns 413 Payload Too Large
        let big_req = Request::builder()
            .method(http::Method::POST)
            .uri(format!("https://127.0.0.1:{peerd_port}/v1/import"))
            .header("authorization", &auth)
            .header("content-type", "application/json")
            .body(Full::new(Bytes::from(vec![b' '; 70 * 1024])))
            .unwrap();
        let big_res = client.request(big_req).await.unwrap();
        assert_eq!(big_res.status(), StatusCode::PAYLOAD_TOO_LARGE);

        // Path traversal entries are ignored
        assert!(safe_rel_parts("../etc/passwd/session.jsonl").is_none());
        assert!(safe_rel_parts("proj/sid/evil.txt").is_none());
        assert!(safe_rel_parts("proj/sid/session.v4.jsonl.zstd").is_some());

        peerd_task.abort();
        mock_task.abort();
        unsafe {
            match prev_home { Some(v) => std::env::set_var("BS_HOME", v), None => std::env::remove_var("BS_HOME") }
            match prev_store { Some(v) => std::env::set_var("BS_SESSION_STORE", v), None => std::env::remove_var("BS_SESSION_STORE") }
        }
        let _ = fs::remove_dir_all(&tmp);
    }
}
