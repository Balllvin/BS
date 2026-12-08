use serde::{Deserialize, Serialize};
use std::time::{Instant, SystemTime, UNIX_EPOCH};
use url::Url;

pub fn is_loopback_url(raw: Option<&str>) -> bool {
    let Some(raw) = raw else { return false };
    let Ok(u) = Url::parse(raw) else { return false };
    if u.scheme() != "http" && u.scheme() != "https" {
        return false;
    }
    let Some(host) = u.host_str() else { return false };
    let h = host.trim_start_matches('[').trim_end_matches(']').to_ascii_lowercase();
    h == "127.0.0.1"
        || h == "localhost"
        || h == "::1"
        || h == "0:0:0:0:0:0:0:1"
        || h.ends_with(".localhost")
}

pub fn is_private_peer_url(raw: Option<&str>) -> bool {
    if is_loopback_url(raw) {
        return true;
    }
    let Some(raw) = raw else { return false };
    let Ok(u) = Url::parse(raw) else { return false };
    if u.scheme() != "http" && u.scheme() != "https" {
        return false;
    }
    let Some(host) = u.host_str() else { return false };
    let h = host.trim_start_matches('[').trim_end_matches(']').to_ascii_lowercase();
    if h.ends_with(".local") || h.ends_with(".home") || h.ends_with(".ts.net") {
        return true;
    }
    if let Ok(ip) = h.parse::<std::net::Ipv4Addr>() {
        let o = ip.octets();
        return o[0] == 10
            || (o[0] == 172 && (16..=31).contains(&o[1]))
            || (o[0] == 192 && o[1] == 168)
            || (o[0] == 100 && (64..=127).contains(&o[1]))
            || o[0] == 127;
    }
    false
}

pub fn is_chat_completions_url(raw: &str) -> bool {
    if !is_private_peer_url(Some(raw)) {
        return false;
    }
    if let Ok(u) = Url::parse(raw) {
        u.path().ends_with("/chat/completions")
    } else {
        false
    }
}

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
pub struct LiveStats {
    pub ttft_ms: Option<f64>,
    pub tok_per_sec: Option<f64>,
    pub prompt_tokens: Option<u64>,
    pub cached_tokens: Option<u64>,
    pub cache_pct: Option<u64>,
    pub completion_tokens: Option<u64>,
    pub spec_accepted: Option<u64>,
    pub spec_proposed: Option<u64>,
    pub ts: u64,
}

#[derive(Debug)]
pub struct SseTracker {
    pub start: Instant,
    pub first_token_at: Option<Instant>,
    pub tokens_seen: u64,
    pub ttft_ms: Option<f64>,
    pub tok_per_sec: Option<f64>,
    pub prompt_tokens: Option<u64>,
    pub cached_tokens: Option<u64>,
    pub cache_pct: Option<u64>,
    pub completion_tokens: Option<u64>,
    pub spec_accepted: Option<u64>,
    pub spec_proposed: Option<u64>,
    buf: String,
    text_tail: String,
    think_tail: String,
}

impl Default for SseTracker {
    fn default() -> Self {
        Self::new()
    }
}

impl SseTracker {
    pub fn new() -> Self {
        Self {
            start: Instant::now(),
            first_token_at: None,
            tokens_seen: 0,
            ttft_ms: None,
            tok_per_sec: None,
            prompt_tokens: None,
            cached_tokens: None,
            cache_pct: None,
            completion_tokens: None,
            spec_accepted: None,
            spec_proposed: None,
            buf: String::new(),
            text_tail: String::new(),
            think_tail: String::new(),
        }
    }

    pub fn ingest_chunk(&mut self, chunk: &str) -> bool {
        self.buf.push_str(chunk);
        let mut loop_detected = false;
        while let Some(pos) = self.buf.find('\n') {
            let line = self.buf[..pos].trim_end_matches('\r').to_string();
            self.buf.drain(..=pos);
            if let Some(payload) = line.strip_prefix("data:") {
                if self.ingest_payload(payload.trim()) {
                    loop_detected = true;
                }
            }
        }
        loop_detected
    }

    pub fn ingest_payload(&mut self, payload: &str) -> bool {
        if payload.is_empty() || payload == "[DONE]" {
            return false;
        }
        let Ok(v) = serde_json::from_str::<serde_json::Value>(payload) else {
            return false;
        };
        let mut loop_hit = false;

        if let Some(choices) = v.get("choices").and_then(|c| c.as_array()) {
            for ch in choices {
                if let Some(delta) = ch.get("delta") {
                    for (field, is_think) in [("content", false), ("reasoning_content", true), ("reasoning", true)] {
                        if let Some(s) = delta.get(field).and_then(|x| x.as_str()) {
                            if !s.is_empty() {
                                if self.first_token_at.is_none() {
                                    self.first_token_at = Some(Instant::now());
                                    if self.ttft_ms.is_none() {
                                        self.ttft_ms = Some(self.start.elapsed().as_secs_f64() * 1000.0);
                                    }
                                }
                                self.tokens_seen += 1;
                                let elapsed = self
                                    .first_token_at
                                    .map(|t| t.elapsed().as_secs_f64())
                                    .unwrap_or(0.0);
                                if elapsed > 0.05 && self.tokens_seen > 1 {
                                    self.tok_per_sec = Some(((self.tokens_seen - 1) as f64 / elapsed * 10.0).round() / 10.0);
                                }
                                let tail = if is_think { &mut self.think_tail } else { &mut self.text_tail };
                                tail.push_str(s);
                                if tail.len() > 2400 {
                                    let keep = tail.len() - 1600;
                                    let cut = tail.ceil_char_boundary(keep);
                                    tail.drain(..cut);
                                }
                                if tail.len() >= 240 && has_repetition_loop(tail) {
                                    loop_hit = true;
                                }
                            }
                        }
                    }
                }
            }
        }

        if let Some(stats) = v.get("stats").and_then(|s| s.as_object()) {
            if let Some(pt) = stats.get("prompt_tokens").and_then(|x| x.as_u64()) {
                self.prompt_tokens = Some(pt);
            }
            if let Some(rt) = stats.get("reused_tokens").and_then(|x| x.as_u64()) {
                self.cached_tokens = Some(rt);
                if let Some(pt) = self.prompt_tokens {
                    if pt > 0 {
                        self.cache_pct = Some(((rt as f64 / pt as f64) * 100.0).round() as u64);
                    }
                }
            }
            if let Some(dt) = stats.get("decode_tokens").and_then(|x| x.as_u64()) {
                self.completion_tokens = Some(dt);
            }
            if let Some(tps) = stats.get("decode_tok_s").and_then(|x| x.as_f64()) {
                if tps > 0.0 {
                    self.tok_per_sec = Some((tps * 10.0).round() / 10.0);
                }
            }
            if let Some(ttft) = stats.get("ttft_s").and_then(|x| x.as_f64()) {
                if ttft >= 0.0 {
                    self.ttft_ms = Some((ttft * 10000.0).round() / 10.0);
                }
            }
            if let Some(sa) = stats.get("spec_accepted").and_then(|x| x.as_u64()) {
                self.spec_accepted = Some(sa);
            }
            if let Some(sp) = stats.get("spec_proposed").and_then(|x| x.as_u64()) {
                self.spec_proposed = Some(sp);
            }
        }

        if let Some(usage) = v.get("usage").and_then(|u| u.as_object()) {
            if let Some(pt) = usage.get("prompt_tokens").and_then(|x| x.as_u64()) {
                self.prompt_tokens = Some(pt);
            }
            if let Some(ct) = usage.get("completion_tokens").and_then(|x| x.as_u64()) {
                self.completion_tokens = Some(ct);
            }
            let cached = usage
                .get("prompt_tokens_details")
                .and_then(|d| d.get("cached_tokens"))
                .and_then(|x| x.as_u64());
            if let Some(c) = cached {
                self.cached_tokens = Some(c);
                if let Some(pt) = self.prompt_tokens {
                    if pt > 0 {
                        self.cache_pct = Some(((c as f64 / pt as f64) * 100.0).round() as u64);
                    }
                }
            }
        }

        if let Some(timings) = v.get("timings").and_then(|t| t.as_object()) {
            if let Some(pm) = timings.get("prompt_ms").and_then(|x| x.as_f64()) {
                self.ttft_ms = Some(pm);
            }
            if let Some(ps) = timings.get("predicted_per_second").and_then(|x| x.as_f64()) {
                self.tok_per_sec = Some((ps * 10.0).round() / 10.0);
            }
            if let Some(cp) = timings.get("cache_n").and_then(|x| x.as_u64()) {
                self.cached_tokens = Some(cp);
            }
        }

        loop_hit
    }

    pub fn snapshot(&self) -> LiveStats {
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_millis() as u64)
            .unwrap_or(0);
        LiveStats {
            ttft_ms: self.ttft_ms,
            tok_per_sec: self.tok_per_sec,
            prompt_tokens: self.prompt_tokens,
            cached_tokens: self.cached_tokens,
            cache_pct: self.cache_pct,
            completion_tokens: self.completion_tokens,
            spec_accepted: self.spec_accepted,
            spec_proposed: self.spec_proposed,
            ts,
        }
    }
}

pub fn has_repetition_loop(text: &str) -> bool {
    let bytes = text.as_bytes();
    let n = bytes.len();
    for period in 24..=120usize {
        if period * 4 > n {
            break;
        }
        let a = &bytes[n - period..n];
        let b = &bytes[n - 2 * period..n - period];
        let c = &bytes[n - 3 * period..n - 2 * period];
        if a == b && b == c {
            return true;
        }
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn private_peer_and_stats() {
        assert!(is_loopback_url(Some("http://127.0.0.1:8080/v1")));
        assert!(!is_loopback_url(Some("http://192.168.1.50:8080/v1")));
        assert!(is_private_peer_url(Some("http://192.168.1.50:8080/v1")));
        assert!(is_private_peer_url(Some("http://100.64.0.1:7473/v1")));
        assert!(is_private_peer_url(Some("https://mac.local:7473/v1")));
        assert!(!is_private_peer_url(Some("https://openrouter.ai/api/v1")));
        assert!(is_chat_completions_url("http://192.168.1.50:8080/v1/chat/completions"));

        let mut tr = SseTracker::new();
        let hit = tr.ingest_payload(r#"{"choices":[{"delta":{"content":"hi"}}],"stats":{"prompt_tokens":100,"reused_tokens":80,"decode_tokens":10,"decode_tok_s":112.4,"ttft_s":0.033,"spec_accepted":12,"spec_proposed":18}}"#);
        assert!(!hit);
        let s = tr.snapshot();
        assert_eq!(s.prompt_tokens, Some(100));
        assert_eq!(s.cached_tokens, Some(80));
        assert_eq!(s.cache_pct, Some(80));
        assert_eq!(s.tok_per_sec, Some(112.4));
        assert_eq!(s.ttft_ms, Some(33.0));
        assert_eq!(s.spec_accepted, Some(12));
        assert_eq!(s.spec_proposed, Some(18));

        let rep = "repeating phrase segment ".repeat(10);
        assert!(has_repetition_loop(&rep));
    }
}
