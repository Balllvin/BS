use crate::local_opt::{LiveStats, SseTracker, is_private_peer_url};
use bytes::{Buf, Bytes};
use http::{HeaderMap, HeaderName, HeaderValue, Method, Request, StatusCode, Uri};
use http_body_util::{BodyExt, Full};
use hyper_util::client::legacy::Client;
use hyper_util::client::legacy::connect::HttpConnector;
use hyper_util::rt::TokioExecutor;
use rustls::client::danger::{HandshakeSignatureValid, ServerCertVerified, ServerCertVerifier};
use rustls::pki_types::{CertificateDer, ServerName, UnixTime};
use rustls::{ClientConfig, DigitallySignedStruct, Error as RustlsError, RootCertStore, SignatureScheme};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use sha2::{Digest, Sha256};
use std::collections::BTreeMap;
use std::pin::Pin;
use std::sync::{Arc, OnceLock};
use std::task::{Context, Poll};
use std::time::Duration;
use tokio::io::{AsyncRead, AsyncWrite, ReadBuf};
use tokio::net::TcpStream;
use tokio::sync::mpsc;
use tokio_rustls::TlsConnector;

pub fn ensure_crypto_provider() {
    static ONCE: OnceLock<()> = OnceLock::new();
    ONCE.get_or_init(|| {
        let _ = rustls::crypto::ring::default_provider().install_default();
    });
}

pub fn cert_fingerprint_hex(der: &[u8]) -> String {
    let digest = Sha256::digest(der);
    let mut s = String::with_capacity(64);
    for b in digest {
        use std::fmt::Write;
        let _ = write!(&mut s, "{b:02x}");
    }
    s
}

#[derive(Debug)]
struct PinnedCertVerifier {
    expected_hex: String,
    algs: rustls::crypto::WebPkiSupportedAlgorithms,
}

impl ServerCertVerifier for PinnedCertVerifier {
    fn verify_server_cert(
        &self,
        end_entity: &CertificateDer<'_>,
        _intermediates: &[CertificateDer<'_>],
        _server_name: &ServerName<'_>,
        _ocsp_response: &[u8],
        _now: UnixTime,
    ) -> Result<ServerCertVerified, RustlsError> {
        let got = cert_fingerprint_hex(end_entity.as_ref());
        let a = got.as_bytes();
        let b = self.expected_hex.as_bytes();
        let mut diff = a.len() ^ b.len();
        for (x, y) in a.iter().zip(b.iter()) {
            diff |= (*x ^ *y) as usize;
        }
        if diff == 0 {
            Ok(ServerCertVerified::assertion())
        } else {
            Err(RustlsError::General(format!(
                "pinned TLS fingerprint mismatch (got {got}, expected {})",
                self.expected_hex
            )))
        }
    }

    fn verify_tls12_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, RustlsError> {
        rustls::crypto::verify_tls12_signature(message, cert, dss, &self.algs)
    }

    fn verify_tls13_signature(
        &self,
        message: &[u8],
        cert: &CertificateDer<'_>,
        dss: &DigitallySignedStruct,
    ) -> Result<HandshakeSignatureValid, RustlsError> {
        rustls::crypto::verify_tls13_signature(message, cert, dss, &self.algs)
    }

    fn supported_verify_schemes(&self) -> Vec<SignatureScheme> {
        self.algs.supported_schemes()
    }
}

#[derive(Clone)]
pub enum MaybeTlsStream {
    Plain(Arc<tokio::sync::Mutex<()>>, ()),
    _Dummy,
}

pub enum TransportStream {
    Tcp(TcpStream),
    Tls(Box<tokio_rustls::client::TlsStream<TcpStream>>),
}

impl AsyncRead for TransportStream {
    fn poll_read(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &mut ReadBuf<'_>,
    ) -> Poll<std::io::Result<()>> {
        match &mut *self {
            Self::Tcp(s) => Pin::new(s).poll_read(cx, buf),
            Self::Tls(s) => Pin::new(s).poll_read(cx, buf),
        }
    }
}

impl AsyncWrite for TransportStream {
    fn poll_write(
        mut self: Pin<&mut Self>,
        cx: &mut Context<'_>,
        buf: &[u8],
    ) -> Poll<std::io::Result<usize>> {
        match &mut *self {
            Self::Tcp(s) => Pin::new(s).poll_write(cx, buf),
            Self::Tls(s) => Pin::new(s).poll_write(cx, buf),
        }
    }

    fn poll_flush(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match &mut *self {
            Self::Tcp(s) => Pin::new(s).poll_flush(cx),
            Self::Tls(s) => Pin::new(s).poll_flush(cx),
        }
    }

    fn poll_shutdown(mut self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<std::io::Result<()>> {
        match &mut *self {
            Self::Tcp(s) => Pin::new(s).poll_shutdown(cx),
            Self::Tls(s) => Pin::new(s).poll_shutdown(cx),
        }
    }
}

impl hyper_util::client::legacy::connect::Connection for TransportStream {
    fn connected(&self) -> hyper_util::client::legacy::connect::Connected {
        hyper_util::client::legacy::connect::Connected::new()
    }
}

#[derive(Clone)]
pub struct FastConnector {
    tls: TlsConnector,
}

impl FastConnector {
    pub fn system_roots() -> Self {
        ensure_crypto_provider();
        let mut root_store = RootCertStore::empty();
        root_store.extend(webpki_roots::TLS_SERVER_ROOTS.iter().cloned());
        let cfg = ClientConfig::builder()
            .with_root_certificates(root_store)
            .with_no_client_auth();
        Self {
            tls: TlsConnector::from(Arc::new(cfg)),
        }
    }

    pub fn pinned(fingerprint_hex: &str) -> Self {
        ensure_crypto_provider();
        let algs = rustls::crypto::ring::default_provider().signature_verification_algorithms;
        let verifier = Arc::new(PinnedCertVerifier {
            expected_hex: fingerprint_hex.trim().to_ascii_lowercase(),
            algs,
        });
        let cfg = ClientConfig::builder()
            .dangerous()
            .with_custom_certificate_verifier(verifier)
            .with_no_client_auth();
        Self {
            tls: TlsConnector::from(Arc::new(cfg)),
        }
    }
}

impl tower_service::Service<Uri> for FastConnector {
    type Response = hyper_util::rt::TokioIo<TransportStream>;
    type Error = Box<dyn std::error::Error + Send + Sync>;
    type Future = Pin<Box<dyn std::future::Future<Output = Result<Self::Response, Self::Error>> + Send>>;

    fn poll_ready(&mut self, _cx: &mut Context<'_>) -> Poll<Result<(), Self::Error>> {
        Poll::Ready(Ok(()))
    }

    fn call(&mut self, uri: Uri) -> Self::Future {
        let tls = self.tls.clone();
        Box::pin(async move {
            let scheme = uri.scheme_str().unwrap_or("http");
            let host = uri.host().ok_or("missing host")?;
            let port = uri.port_u16().unwrap_or(if scheme == "https" { 443 } else { 80 });
            let tcp = TcpStream::connect((host, port)).await?;
            let _ = tcp.set_nodelay(true);
            if scheme == "https" {
                let server_name: ServerName<'static> = if let Ok(ip) = host.parse::<std::net::IpAddr>() {
                    ServerName::IpAddress(ip.into())
                } else {
                    ServerName::try_from(host.to_string())?
                };
                let stream = tls.connect(server_name, tcp).await?;
                Ok(hyper_util::rt::TokioIo::new(TransportStream::Tls(Box::new(stream))))
            } else {
                Ok(hyper_util::rt::TokioIo::new(TransportStream::Tcp(tcp)))
            }
        })
    }
}

pub type HttpClient = Client<FastConnector, Full<Bytes>>;

pub fn shared_client() -> &'static HttpClient {
    static CLIENT: OnceLock<HttpClient> = OnceLock::new();
    CLIENT.get_or_init(|| {
        let mut connector = FastConnector::system_roots();
        let _ = &mut connector;
        Client::builder(TokioExecutor::new())
            .pool_idle_timeout(Duration::from_secs(90))
            .pool_max_idle_per_host(8)
            .build(connector)
    })
}

pub fn pinned_client(fingerprint_hex: &str) -> HttpClient {
    Client::builder(TokioExecutor::new())
        .pool_idle_timeout(Duration::from_secs(120))
        .pool_max_idle_per_host(8)
        .build(FastConnector::pinned(fingerprint_hex))
}

// Keep unused HttpConnector import clean if needed elsewhere
pub fn _plain_connector() -> HttpConnector {
    let mut c = HttpConnector::new();
    c.set_nodelay(true);
    c
}

pub async fn http_get_bytes_with(
    client: &HttpClient,
    url: &str,
    headers: &[(&str, &str)],
    timeout_ms: u64,
) -> Result<(StatusCode, Vec<u8>), String> {
    let uri: Uri = url.parse().map_err(|e| format!("bad url {url}: {e}"))?;
    let mut builder = Request::builder().method(Method::GET).uri(uri);
    for (k, v) in headers {
        builder = builder.header(*k, *v);
    }
    let req = builder
        .body(Full::new(Bytes::new()))
        .map_err(|e| e.to_string())?;
    let fut = async {
        let res = client.request(req).await.map_err(|e| e.to_string())?;
        let status = res.status();
        let body = res.into_body().collect().await.map_err(|e| e.to_string())?.to_bytes();
        Ok::<_, String>((status, body.to_vec()))
    };
    tokio::time::timeout(Duration::from_millis(timeout_ms), fut)
        .await
        .map_err(|_| format!("GET {url} timed out after {timeout_ms}ms"))?
}

pub async fn http_get_text(url: &str, bearer: Option<&str>, timeout_ms: u64) -> Result<String, String> {
    let mut hdrs: Vec<(&str, String)> = vec![("user-agent", format!("bscode/{}", crate::brand::VERSION))];
    if let Some(tok) = bearer {
        hdrs.push(("authorization", format!("Bearer {tok}")));
    }
    let refs: Vec<(&str, &str)> = hdrs.iter().map(|(k, v)| (*k, v.as_str())).collect();
    let (status, bytes) = http_get_bytes_with(shared_client(), url, &refs, timeout_ms).await?;
    let text = String::from_utf8_lossy(&bytes).to_string();
    if !status.is_success() {
        return Err(format!("HTTP {}: {}", status.as_u16(), text.chars().take(240).collect::<String>()));
    }
    Ok(text)
}

pub async fn http_post_json_with(
    client: &HttpClient,
    url: &str,
    headers: &[(&str, &str)],
    body: &Value,
    timeout_ms: u64,
) -> Result<(StatusCode, Value), String> {
    let uri: Uri = url.parse().map_err(|e| format!("bad url {url}: {e}"))?;
    let payload = serde_json::to_vec(body).map_err(|e| e.to_string())?;
    let mut builder = Request::builder()
        .method(Method::POST)
        .uri(uri)
        .header("content-type", "application/json");
    for (k, v) in headers {
        builder = builder.header(*k, *v);
    }
    let req = builder
        .body(Full::new(Bytes::from(payload)))
        .map_err(|e| e.to_string())?;
    let fut = async {
        let res = client.request(req).await.map_err(|e| e.to_string())?;
        let status = res.status();
        let bytes = res.into_body().collect().await.map_err(|e| e.to_string())?.to_bytes();
        let parsed = serde_json::from_slice::<Value>(&bytes)
            .unwrap_or_else(|_| Value::String(String::from_utf8_lossy(&bytes).to_string()));
        Ok::<_, String>((status, parsed))
    };
    tokio::time::timeout(Duration::from_millis(timeout_ms), fut)
        .await
        .map_err(|_| format!("POST {url} timed out after {timeout_ms}ms"))?
}

pub async fn http_post_json(
    url: &str,
    headers: &[(&str, &str)],
    body: &Value,
    timeout_ms: u64,
) -> Result<Value, String> {
    let (status, val) = http_post_json_with(shared_client(), url, headers, body, timeout_ms).await?;
    if !status.is_success() {
        return Err(format!("HTTP {}: {}", status.as_u16(), val));
    }
    Ok(val)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
pub enum LlmErrorCode {
    PaymentRequired,
    RateLimited,
    DailyFreeLimit,
    AuthFailed,
    ModelNotFound,
    ProviderError,
    ModelError,
    NetworkError,
    LoopBreak,
}

impl LlmErrorCode {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::PaymentRequired => "PAYMENT_REQUIRED",
            Self::RateLimited => "RATE_LIMITED",
            Self::DailyFreeLimit => "DAILY_FREE_LIMIT",
            Self::AuthFailed => "AUTH_FAILED",
            Self::ModelNotFound => "MODEL_NOT_FOUND",
            Self::ProviderError => "PROVIDER_ERROR",
            Self::ModelError => "MODEL_ERROR",
            Self::NetworkError => "PROVIDER_ERROR",
            Self::LoopBreak => "INTERRUPTED",
        }
    }

    pub fn is_fallback_eligible(self) -> bool {
        matches!(
            self,
            Self::RateLimited | Self::ProviderError | Self::NetworkError | Self::ModelNotFound
        )
    }
}

#[derive(Clone, Debug)]
pub struct LlmError {
    pub code: LlmErrorCode,
    pub status: Option<u16>,
    pub message: String,
}

impl std::fmt::Display for LlmError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        write!(f, "{}", self.message)
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct ToolCallOut {
    pub id: String,
    pub name: String,
    pub arguments: String,
}

#[derive(Clone, Debug)]
pub enum StreamDelta {
    Thinking(String),
    Text(String),
    Stats(LiveStats),
}

#[derive(Clone, Debug)]
pub struct ChatResponse {
    pub text: String,
    pub thinking: String,
    pub tool_calls: Vec<ToolCallOut>,
    pub finish_reason: String,
    pub stats: LiveStats,
}

pub struct ChatRequest<'a> {
    pub base_url: &'a str,
    pub api_kind: Option<&'a str>,
    pub api_key: Option<&'a str>,
    pub model: &'a str,
    pub messages: Vec<Value>,
    pub tools: Vec<Value>,
    pub reasoning_effort: Option<&'a str>,
    pub max_tokens: Option<usize>,
    pub extra_headers: Option<&'a BTreeMap<String, String>>,
    pub peerd_fingerprint: Option<&'a str>,
    pub timeout_ms: u64,
}

pub async fn stream_chat(
    req_in: ChatRequest<'_>,
    tx: Option<mpsc::UnboundedSender<StreamDelta>>,
) -> Result<ChatResponse, LlmError> {
    let client = match req_in.peerd_fingerprint {
        Some(fp) => Some(pinned_client(fp)),
        None => None,
    };
    let client_ref = client.as_ref().unwrap_or_else(|| shared_client());
    let is_anthropic = req_in.api_kind == Some("anthropic-messages");
    let endpoint = if is_anthropic {
        format!("{}/v1/messages", req_in.base_url.trim_end_matches('/'))
    } else if req_in.base_url.trim_end_matches('/').ends_with("/chat/completions") {
        req_in.base_url.to_string()
    } else {
        format!("{}/chat/completions", req_in.base_url.trim_end_matches('/'))
    };

    let uri: Uri = endpoint.parse().map_err(|e| LlmError {
        code: LlmErrorCode::ProviderError,
        status: None,
        message: format!("invalid base URL {endpoint}: {e}"),
    })?;

    let is_private = is_private_peer_url(Some(req_in.base_url));
    let mut body = if is_anthropic {
        build_anthropic_body(&req_in)
    } else {
        let mut obj = serde_json::Map::new();
        obj.insert("model".into(), json!(req_in.model));
        obj.insert("messages".into(), Value::Array(req_in.messages.clone()));
        obj.insert("stream".into(), json!(true));
        if !is_private {
            obj.insert("stream_options".into(), json!({ "include_usage": true }));
        }
        if !req_in.tools.is_empty() {
            obj.insert("tools".into(), Value::Array(req_in.tools.clone()));
            obj.insert("tool_choice".into(), json!("auto"));
        }
        // Never cap private peer / localhost output length artificially.
        if !is_private {
            if let Some(mt) = req_in.max_tokens {
                if mt > 0 {
                    obj.insert("max_tokens".into(), json!(mt));
                }
            }
        }
        if let Some(eff) = req_in.reasoning_effort {
            if !eff.is_empty() {
                let wire = if eff == "off" { "none" } else { eff };
                obj.insert("reasoning_effort".into(), json!(wire));
            }
        }
        Value::Object(obj)
    };
    let _ = &mut body;

    let payload = serde_json::to_vec(&body).map_err(|e| LlmError {
        code: LlmErrorCode::ModelError,
        status: None,
        message: e.to_string(),
    })?;

    let mut builder = Request::builder()
        .method(Method::POST)
        .uri(uri)
        .header("content-type", "application/json")
        .header("accept", "text/event-stream")
        .header("user-agent", format!("bscode/{}", crate::brand::VERSION));

    if is_anthropic {
        if let Some(k) = req_in.api_key {
            builder = builder.header("x-api-key", k);
        }
        builder = builder.header("anthropic-version", "2023-06-01");
    } else if let Some(k) = req_in.api_key {
        builder = builder.header("authorization", format!("Bearer {k}"));
    } else if is_private {
        builder = builder.header("authorization", "Bearer local");
    }

    if let Some(eh) = req_in.extra_headers {
        let mut hm = HeaderMap::new();
        for (k, v) in eh {
            if let (Ok(hn), Ok(hv)) = (HeaderName::try_from(k.as_str()), HeaderValue::try_from(v.as_str())) {
                hm.insert(hn, hv);
            }
        }
        for (k, v) in hm {
            if let Some(name) = k {
                builder = builder.header(name, v);
            }
        }
    }

    let req = builder
        .body(Full::new(Bytes::from(payload)))
        .map_err(|e| LlmError {
            code: LlmErrorCode::ProviderError,
            status: None,
            message: e.to_string(),
        })?;

    let res = tokio::time::timeout(Duration::from_millis(req_in.timeout_ms), client_ref.request(req))
        .await
        .map_err(|_| LlmError {
            code: LlmErrorCode::NetworkError,
            status: None,
            message: format!("request timed out connecting to {endpoint}"),
        })?
        .map_err(|e| LlmError {
            code: LlmErrorCode::NetworkError,
            status: None,
            message: format!("connection error to {endpoint}: {e}"),
        })?;

    let status = res.status();
    if !status.is_success() {
        let err_bytes = res
            .into_body()
            .collect()
            .await
            .map(|b| b.to_bytes())
            .unwrap_or_default();
        let err_text = String::from_utf8_lossy(&err_bytes).to_string();
        return Err(classify_http_error(status.as_u16(), &err_text));
    }

    let mut body_stream = res.into_body();
    let mut sse_buf = String::new();
    let mut tracker = SseTracker::new();
    let mut text = String::new();
    let mut thinking = String::new();
    let mut finish_reason = String::new();
    let mut tool_calls: Vec<ToolCallOut> = Vec::new();
    let mut anthropic_blocks: BTreeMap<usize, ToolCallOut> = BTreeMap::new();
    let mut loop_broken = false;

    while let Some(frame_res) = tokio::time::timeout(Duration::from_millis(req_in.timeout_ms), body_stream.frame())
        .await
        .map_err(|_| LlmError {
            code: LlmErrorCode::NetworkError,
            status: None,
            message: "stream stalled waiting for model chunk".to_string(),
        })?
    {
        let frame = frame_res.map_err(|e| LlmError {
            code: LlmErrorCode::NetworkError,
            status: None,
            message: format!("stream read error: {e}"),
        })?;
        let Ok(chunk) = frame.into_data() else {
            continue;
        };
        let chunk_str = String::from_utf8_lossy(chunk.chunk());
        sse_buf.push_str(&chunk_str);

        while let Some(nl) = sse_buf.find('\n') {
            let line = sse_buf[..nl].trim_end_matches('\r').to_string();
            sse_buf.drain(..=nl);
            if line.is_empty() || line.starts_with(':') {
                continue;
            }
            let Some(data) = line.strip_prefix("data:") else {
                continue;
            };
            let payload = data.trim();
            if payload == "[DONE]" {
                continue;
            }
            if tracker.ingest_payload(payload) {
                loop_broken = true;
            }
            let Ok(v) = serde_json::from_str::<Value>(payload) else {
                continue;
            };
            if is_anthropic {
                handle_anthropic_event(&v, &mut text, &mut thinking, &mut finish_reason, &mut anthropic_blocks, &tx);
            } else {
                handle_openai_event(&v, &mut text, &mut thinking, &mut finish_reason, &mut tool_calls, &tx);
            }
            if let Some(t) = &tx {
                let _ = t.send(StreamDelta::Stats(tracker.snapshot()));
            }
            if loop_broken {
                break;
            }
        }
        if loop_broken {
            break;
        }
    }

    if is_anthropic && !anthropic_blocks.is_empty() {
        for (_idx, tc) in anthropic_blocks {
            tool_calls.push(tc);
        }
    }
    if loop_broken && finish_reason.is_empty() {
        finish_reason = "length".to_string();
    }
    if finish_reason.is_empty() {
        finish_reason = if tool_calls.is_empty() {
            "stop".to_string()
        } else {
            "tool_calls".to_string()
        };
    }

    Ok(ChatResponse {
        text,
        thinking,
        tool_calls,
        finish_reason,
        stats: tracker.snapshot(),
    })
}

fn handle_openai_event(
    v: &Value,
    text: &mut String,
    thinking: &mut String,
    finish_reason: &mut String,
    tool_calls: &mut Vec<ToolCallOut>,
    tx: &Option<mpsc::UnboundedSender<StreamDelta>>,
) {
    let Some(choices) = v.get("choices").and_then(|c| c.as_array()) else {
        return;
    };
    for ch in choices {
        if let Some(fr) = ch.get("finish_reason").and_then(|s| s.as_str()) {
            *finish_reason = fr.to_string();
        }
        let Some(delta) = ch.get("delta") else { continue };
        for field in ["reasoning_content", "reasoning"] {
            if let Some(s) = delta.get(field).and_then(|x| x.as_str()) {
                if !s.is_empty() {
                    thinking.push_str(s);
                    if let Some(t) = tx {
                        let _ = t.send(StreamDelta::Thinking(s.to_string()));
                    }
                }
            }
        }
        if let Some(s) = delta.get("content").and_then(|x| x.as_str()) {
            if !s.is_empty() {
                text.push_str(s);
                if let Some(t) = tx {
                    let _ = t.send(StreamDelta::Text(s.to_string()));
                }
            }
        }
        if let Some(tcs) = delta.get("tool_calls").and_then(|a| a.as_array()) {
            for tc in tcs {
                let idx = tc.get("index").and_then(|x| x.as_u64()).unwrap_or(0) as usize;
                while tool_calls.len() <= idx {
                    tool_calls.push(ToolCallOut {
                        id: format!("call_{}", tool_calls.len()),
                        name: String::new(),
                        arguments: String::new(),
                    });
                }
                if let Some(id) = tc.get("id").and_then(|s| s.as_str()) {
                    if !id.is_empty() {
                        tool_calls[idx].id = id.to_string();
                    }
                }
                if let Some(func) = tc.get("function") {
                    if let Some(name) = func.get("name").and_then(|s| s.as_str()) {
                        tool_calls[idx].name.push_str(name);
                    }
                    if let Some(args) = func.get("arguments").and_then(|s| s.as_str()) {
                        tool_calls[idx].arguments.push_str(args);
                    }
                }
            }
        }
    }
}

fn build_anthropic_body(req: &ChatRequest<'_>) -> Value {
    let mut system_parts = Vec::new();
    let mut msgs = Vec::new();
    for m in &req.messages {
        let role = m.get("role").and_then(|r| r.as_str()).unwrap_or("user");
        if role == "system" {
            if let Some(s) = m.get("content").and_then(|c| c.as_str()) {
                system_parts.push(s.to_string());
            }
        } else if role == "tool" {
            let tid = m.get("tool_call_id").and_then(|x| x.as_str()).unwrap_or("call_0");
            let content = m.get("content").and_then(|x| x.as_str()).unwrap_or("");
            msgs.push(json!({
                "role": "user",
                "content": [{ "type": "tool_result", "tool_use_id": tid, "content": content }]
            }));
        } else {
            msgs.push(m.clone());
        }
    }
    let mut obj = serde_json::Map::new();
    obj.insert("model".into(), json!(req.model));
    obj.insert("messages".into(), Value::Array(msgs));
    obj.insert("max_tokens".into(), json!(req.max_tokens.unwrap_or(16384)));
    obj.insert("stream".into(), json!(true));
    if !system_parts.is_empty() {
        obj.insert("system".into(), json!(system_parts.join("\n\n")));
    }
    if !req.tools.is_empty() {
        let atools: Vec<Value> = req
            .tools
            .iter()
            .filter_map(|t| {
                let f = t.get("function")?;
                Some(json!({
                    "name": f.get("name")?,
                    "description": f.get("description").cloned().unwrap_or(json!("")),
                    "input_schema": f.get("parameters").cloned().unwrap_or(json!({"type":"object"}))
                }))
            })
            .collect();
        obj.insert("tools".into(), Value::Array(atools));
    }
    Value::Object(obj)
}

fn handle_anthropic_event(
    v: &Value,
    text: &mut String,
    thinking: &mut String,
    finish_reason: &mut String,
    blocks: &mut BTreeMap<usize, ToolCallOut>,
    tx: &Option<mpsc::UnboundedSender<StreamDelta>>,
) {
    let kind = v.get("type").and_then(|s| s.as_str()).unwrap_or("");
    match kind {
        "content_block_start" => {
            let idx = v.get("index").and_then(|x| x.as_u64()).unwrap_or(0) as usize;
            if let Some(cb) = v.get("content_block") {
                if cb.get("type").and_then(|s| s.as_str()) == Some("tool_use") {
                    blocks.insert(
                        idx,
                        ToolCallOut {
                            id: cb.get("id").and_then(|s| s.as_str()).unwrap_or("call_0").to_string(),
                            name: cb.get("name").and_then(|s| s.as_str()).unwrap_or("").to_string(),
                            arguments: String::new(),
                        },
                    );
                }
            }
        }
        "content_block_delta" => {
            let idx = v.get("index").and_then(|x| x.as_u64()).unwrap_or(0) as usize;
            if let Some(d) = v.get("delta") {
                match d.get("type").and_then(|s| s.as_str()).unwrap_or("") {
                    "text_delta" => {
                        if let Some(s) = d.get("text").and_then(|x| x.as_str()) {
                            text.push_str(s);
                            if let Some(t) = tx {
                                let _ = t.send(StreamDelta::Text(s.to_string()));
                            }
                        }
                    }
                    "thinking_delta" => {
                        if let Some(s) = d.get("thinking").and_then(|x| x.as_str()) {
                            thinking.push_str(s);
                            if let Some(t) = tx {
                                let _ = t.send(StreamDelta::Thinking(s.to_string()));
                            }
                        }
                    }
                    "input_json_delta" => {
                        if let Some(s) = d.get("partial_json").and_then(|x| x.as_str()) {
                            if let Some(b) = blocks.get_mut(&idx) {
                                b.arguments.push_str(s);
                            }
                        }
                    }
                    _ => {}
                }
            }
        }
        "message_delta" => {
            if let Some(sr) = v.get("delta").and_then(|d| d.get("stop_reason")).and_then(|s| s.as_str()) {
                *finish_reason = if sr == "tool_use" { "tool_calls".to_string() } else { sr.to_string() };
            }
        }
        _ => {}
    }
}

pub fn classify_http_error(status: u16, body: &str) -> LlmError {
    let lower = body.to_ascii_lowercase();
    let code = if status == 402 {
        LlmErrorCode::PaymentRequired
    } else if status == 401 || status == 403 {
        LlmErrorCode::AuthFailed
    } else if status == 429 {
        if lower.contains("daily") || lower.contains("free-models-per-day") {
            LlmErrorCode::DailyFreeLimit
        } else {
            LlmErrorCode::RateLimited
        }
    } else if status == 404 {
        LlmErrorCode::ModelNotFound
    } else if status >= 500 {
        LlmErrorCode::ProviderError
    } else {
        LlmErrorCode::ModelError
    };
    let clipped: String = body.chars().take(300).collect();
    LlmError {
        code,
        status: Some(status),
        message: format!("HTTP {status}: {clipped}"),
    }
}
