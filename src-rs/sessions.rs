use crate::config::{harness_dir, paths, write_atomic, write_json_atomic};
use chrono::{DateTime, Local};
use serde::{Deserialize, Serialize};
use serde_json::{Map, Value, json};
use std::collections::{BTreeMap, BTreeSet};
use std::env;
use std::fs::{self, File, OpenOptions};
use std::io::{BufRead, BufReader, Cursor, Read, Write};
use std::os::unix::fs::{OpenOptionsExt, PermissionsExt};
use std::os::unix::io::AsRawFd;
use std::path::{Component, Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

pub const ZSTD_MAGIC: [u8; 4] = [0x28, 0xb5, 0x2f, 0xfd];

pub fn is_temp_project_key(key: &str) -> bool {
    let lower = key.to_ascii_lowercase();
    lower == "_no-cwd"
        || lower.starts_with("--var-folders-")
        || lower.starts_with("--private-var-folders-")
        || lower.starts_with("--tmp-")
}

const HEADER_FAST_READ_BYTES: usize = 64 * 1024;
const TRACE_IDX_RECORD_BYTES: usize = 16;

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct SessionMeta {
    pub id: String,
    pub cwd: String,
    pub dir: PathBuf,
    pub file: PathBuf,
    pub file_name: String,
    pub mtime_ms: u64,
    pub size: u64,
    pub turns: usize,
    pub title: String,
    pub custom_title: Option<String>,
    pub first_prompt: String,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
pub struct ParsedSession {
    pub header: Value,
    pub events: Vec<Value>,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
struct DiskIndexEntry {
    sig: String,
    info: Option<SessionMeta>,
}

fn now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn normalize_path(path: &Path) -> PathBuf {
    if let Ok(canon) = fs::canonicalize(path) {
        return canon;
    }
    let abs = if path.is_absolute() {
        path.to_path_buf()
    } else {
        env::current_dir()
            .unwrap_or_else(|_| PathBuf::from("."))
            .join(path)
    };
    let mut out = PathBuf::new();
    for comp in abs.components() {
        match comp {
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            c => out.push(c.as_os_str()),
        }
    }
    out
}

fn isolated_home() -> bool {
    let Ok(bs_env) = env::var("BS_HOME") else {
        return false;
    };
    if bs_env.trim().is_empty() {
        return false;
    }
    let Some(home) = dirs::home_dir() else {
        return true;
    };
    normalize_path(Path::new(bs_env.trim())) != normalize_path(&home.join(".bs"))
}

pub fn sessions_root() -> PathBuf {
    if let Ok(v) = env::var("BS_SESSION_STORE") {
        let trimmed = v.trim();
        if !trimmed.is_empty() {
            return PathBuf::from(trimmed);
        }
    }
    if isolated_home() {
        return paths().harness_home.join("sessions");
    }
    dirs::home_dir()
        .unwrap_or_else(|| PathBuf::from("."))
        .join(".dsh")
        .join("sessions")
}

pub fn project_key(cwd: &str) -> String {
    let mut readable = String::with_capacity(cwd.len());
    let mut separator_run = false;
    for unit in cwd.encode_utf16() {
        if unit == b'/' as u16 || unit == b'\\' as u16 || unit == b':' as u16 {
            if !separator_run {
                readable.push('-');
                separator_run = true;
            }
        } else if unit <= 0x7f
            && matches!(
                unit as u8,
                b'A'..=b'Z' | b'a'..=b'z' | b'0'..=b'9' | b'.' | b'_' | b'-'
            )
        {
            readable.push(unit as u8 as char);
            separator_run = false;
        } else {
            use std::fmt::Write;
            let _ = write!(readable, "~{:04X}", unit);
            separator_run = false;
        }
    }
    let trimmed = readable.trim_start_matches('-');
    let body = if trimmed.is_empty() { "root" } else { trimmed };
    let end = body
        .char_indices()
        .nth(251)
        .map(|(idx, _)| idx)
        .unwrap_or(body.len());
    format!("--{}--", &body[..end])
}

fn find_zstd_offsets(buf: &[u8]) -> Vec<usize> {
    let mut offsets = Vec::new();
    let mut i = 0;
    while i + 4 <= buf.len() {
        if buf[i..i + 4] == ZSTD_MAGIC {
            offsets.push(i);
            i += 4;
        } else {
            i += 1;
        }
    }
    offsets
}

pub fn decode_zstd_frames(buf: &[u8]) -> Result<Vec<u8>, String> {
    if buf.is_empty() {
        return Ok(Vec::new());
    }
    if !buf.starts_with(&ZSTD_MAGIC) {
        return Ok(buf.to_vec());
    }

    let mut offsets = find_zstd_offsets(buf);
    offsets.push(buf.len());

    let mut out = Vec::new();
    let mut start = 0usize;
    let mut decoded_frames = 0usize;
    let mut last_err: Option<String> = None;

    for k in 1..offsets.len() {
        let slice = &buf[offsets[start]..offsets[k]];
        match zstd::stream::decode_all(slice) {
            Ok(chunk) => {
                out.extend_from_slice(&chunk);
                decoded_frames += 1;
                start = k;
            }
            Err(e) => {
                last_err = Some(e.to_string());
            }
        }
    }

    if decoded_frames > 0 {
        return Ok(out);
    }

    // Fallback for a single valid frame followed by a truncated non-magic tail (< 4 bytes).
    if let Ok(mut decoder) = zstd::stream::read::Decoder::new(Cursor::new(buf)) {
        let mut partial = Vec::new();
        let mut tmp = [0u8; 8192];
        loop {
            match decoder.read(&mut tmp) {
                Ok(0) => break,
                Ok(n) => partial.extend_from_slice(&tmp[..n]),
                Err(_) => break,
            }
        }
        if !partial.is_empty() {
            return Ok(partial);
        }
    }

    Err(format!(
        "zstd decode failed: {}",
        last_err.unwrap_or_else(|| "invalid zstd stream".to_string())
    ))
}

pub fn read_header_fast(file: &Path) -> Option<Value> {
    let mut f = File::open(file).ok()?;
    let mut buf = vec![0u8; HEADER_FAST_READ_BYTES];
    let mut total = 0usize;
    while total < buf.len() {
        let n = f.read(&mut buf[total..]).ok()?;
        if n == 0 {
            break;
        }
        total += n;
    }
    if total == 0 {
        return None;
    }
    let chunk = &buf[..total];

    if !chunk.starts_with(&ZSTD_MAGIC) {
        if let Some(nl) = chunk.iter().position(|&b| b == b'\n') {
            let line = std::str::from_utf8(&chunk[..nl]).ok()?.trim();
            return serde_json::from_str::<Value>(line).ok();
        }
        if total < HEADER_FAST_READ_BYTES {
            let line = std::str::from_utf8(chunk).ok()?.trim();
            return serde_json::from_str::<Value>(line).ok();
        }
        drop(f);
        let f2 = File::open(file).ok()?;
        let mut reader = BufReader::new(f2);
        let mut line = String::new();
        reader.read_line(&mut line).ok()?;
        return serde_json::from_str::<Value>(line.trim()).ok();
    }

    let mut offsets = find_zstd_offsets(chunk);
    if !offsets.contains(&chunk.len()) {
        offsets.push(chunk.len());
    }
    for &end in offsets.iter().skip(1) {
        if let Ok(decoded) = zstd::stream::decode_all(&chunk[..end]) {
            if let Ok(text) = std::str::from_utf8(&decoded) {
                if let Some(first) = text.split('\n').next() {
                    if let Ok(val) = serde_json::from_str::<Value>(first.trim()) {
                        return Some(val);
                    }
                }
            }
        }
    }

    // Fallback: stream frame 0 line 1 (covers >64KB frame 0 or truncated trailing bytes).
    drop(f);
    let f2 = File::open(file).ok()?;
    let decoder = zstd::stream::read::Decoder::new(f2).ok()?;
    let mut reader = BufReader::new(decoder);
    let mut line = String::new();
    match reader.read_line(&mut line) {
        Ok(0) => None,
        Ok(_) | Err(_) if !line.trim().is_empty() => {
            serde_json::from_str::<Value>(line.trim()).ok()
        }
        _ => None,
    }
}

pub fn rewrite_session_header_cwd(buf: &[u8], new_cwd: &str) -> Result<Vec<u8>, String> {
    let rewrite_text = |text: &str| -> Result<String, String> {
        let (first, rest) = match text.find('\n') {
            Some(nl) => (&text[..nl], &text[nl..]),
            None => (text, "\n"),
        };
        let mut header: Value = serde_json::from_str(first)
            .map_err(|e| format!("invalid session header JSON: {e}"))?;
        if header.get("type").and_then(|v| v.as_str()) != Some("session") {
            return Err("first line is not a DSH session header".to_string());
        }
        let obj = header
            .as_object_mut()
            .ok_or_else(|| "session header must be a JSON object".to_string())?;
        obj.insert("cwd".to_string(), Value::String(new_cwd.to_string()));
        let mut out = serde_json::to_string(&header).map_err(|e| e.to_string())?;
        out.push_str(rest);
        Ok(out)
    };

    if !buf.starts_with(&ZSTD_MAGIC) {
        let text =
            std::str::from_utf8(buf).map_err(|e| format!("session header is not UTF-8: {e}"))?;
        return Ok(rewrite_text(text)?.into_bytes());
    }

    let mut offsets = find_zstd_offsets(buf);
    offsets.push(buf.len());

    let mut frame0_end: Option<usize> = None;
    let mut frame0_bytes: Vec<u8> = Vec::new();
    for &end in offsets.iter().skip(1) {
        if let Ok(decoded) = zstd::stream::decode_all(&buf[..end]) {
            frame0_end = Some(end);
            frame0_bytes = decoded;
            break;
        }
    }
    let frame0_end =
        frame0_end.ok_or_else(|| "could not decode frame 0 of zstd session log".to_string())?;
    let frame0_text = std::str::from_utf8(&frame0_bytes)
        .map_err(|e| format!("frame 0 is not UTF-8: {e}"))?;
    let updated = rewrite_text(frame0_text)?;
    let compressed = zstd::stream::encode_all(Cursor::new(updated.as_bytes()), 3)
        .map_err(|e| format!("zstd encode frame 0 failed: {e}"))?;

    let mut out = Vec::with_capacity(compressed.len() + (buf.len() - frame0_end));
    out.extend_from_slice(&compressed);
    out.extend_from_slice(&buf[frame0_end..]);
    Ok(out)
}

fn log_version_key(name: &str) -> Option<(u64, u8)> {
    let rest = name.strip_prefix("session")?;
    let (ver, after_ver) = if let Some(after_dot) = rest.strip_prefix(".v") {
        let digits_len = after_dot.bytes().take_while(|b| b.is_ascii_digit()).count();
        if digits_len == 0 {
            return None;
        }
        let ver: u64 = after_dot[..digits_len].parse().ok()?;
        (ver, &after_dot[digits_len..])
    } else {
        (0u64, rest)
    };
    match after_ver {
        ".jsonl.zstd" => Some((ver, 1)),
        ".jsonl" => Some((ver, 0)),
        _ => None,
    }
}

fn log_file_in(dir: &Path) -> Option<PathBuf> {
    let entries = fs::read_dir(dir).ok()?;
    let mut best: Option<((u64, u8), PathBuf)> = None;
    for entry in entries.flatten() {
        let name_os = entry.file_name();
        let Some(name) = name_os.to_str() else {
            continue;
        };
        if let Some(key) = log_version_key(name) {
            if best.as_ref().is_none_or(|(bk, _)| key > *bk) {
                best = Some((key, entry.path()));
            }
        }
    }
    best.map(|(_, p)| p)
}

fn text_of(content: &Value) -> String {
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

fn truncate_chars(s: &str, max_chars: usize) -> &str {
    match s.char_indices().nth(max_chars) {
        Some((idx, _)) => &s[..idx],
        None => s,
    }
}

fn file_mtime_and_size(file: &Path) -> Option<(u64, u64)> {
    let st = fs::metadata(file).ok()?;
    let mtime_ms = st
        .modified()
        .ok()
        .and_then(|t| t.duration_since(UNIX_EPOCH).ok())
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0);
    Some((mtime_ms, st.len()))
}

pub fn custom_titles() -> BTreeMap<String, String> {
    let p = paths().session_titles;
    fs::read_to_string(&p)
        .ok()
        .and_then(|raw| serde_json::from_str::<BTreeMap<String, String>>(&raw).ok())
        .unwrap_or_default()
}

pub fn rename_session(id: &str, title: &str) -> Result<(), String> {
    let mut titles = custom_titles();
    if title.is_empty() && !titles.contains_key(id) {
        return Ok(());
    }
    if title.is_empty() {
        titles.remove(id);
    } else {
        titles.insert(id.to_string(), title.to_string());
    }
    write_json_atomic(&paths().session_titles, &titles, 0o600)
}

fn valid_session_id(id: &str) -> bool {
    !id.is_empty()
        && id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
}

fn session_dir_by_id(id: &str) -> Option<PathBuf> {
    if !valid_session_id(id) {
        return None;
    }
    let root = sessions_root();
    let projs = fs::read_dir(&root).ok()?;
    for proj in projs.flatten() {
        let name = proj.file_name();
        if name.to_string_lossy().starts_with('.') {
            continue;
        }
        let cand = proj.path().join(id);
        if cand.is_dir() {
            return Some(cand);
        }
    }
    None
}

pub fn delete_session(id: &str) -> Result<(), String> {
    let dir = session_dir_by_id(id).ok_or_else(|| format!("session not found: {id}"))?;
    let root = sessions_root();
    let norm_root = normalize_path(&root);
    let norm_dir = normalize_path(&dir);
    if !norm_dir.starts_with(&norm_root) || norm_dir == norm_root {
        return Err("refusing to delete outside the sessions folder".to_string());
    }

    let trash = root.join(format!(".deleting-{}-{}-{}", std::process::id(), now_ms(), id));
    let mut gone = false;
    match fs::rename(&dir, &trash) {
        Ok(()) => {}
        Err(e) if e.kind() == std::io::ErrorKind::NotFound => gone = true,
        Err(e) => return Err(format!("rename {}: {e}", dir.display())),
    }
    if !gone {
        let _ = fs::remove_dir_all(&trash);
    }
    if let Some(proj_dir) = dir.parent() {
        let _ = fs::remove_dir(proj_dir);
    }
    let _ = rename_session(id, "");
    Ok(())
}

pub fn read_events(file: &Path) -> Result<ParsedSession, String> {
    let raw = fs::read(file).map_err(|e| format!("read {}: {e}", file.display()))?;
    let decoded = decode_zstd_frames(&raw)?;
    let text = String::from_utf8_lossy(&decoded);
    let mut parsed = Vec::new();
    for line in text.split('\n') {
        let trimmed = line.trim();
        if trimmed.is_empty() {
            continue;
        }
        if let Ok(val) = serde_json::from_str::<Value>(trimmed) {
            parsed.push(val);
        }
    }
    let header = if parsed
        .first()
        .and_then(|v| v.get("type"))
        .and_then(|v| v.as_str())
        == Some("session")
    {
        parsed.remove(0)
    } else {
        Value::Object(Map::new())
    };
    Ok(ParsedSession {
        header,
        events: parsed,
    })
}

fn load_disk_index(idx_path: &Path) -> BTreeMap<String, DiskIndexEntry> {
    fs::read_to_string(idx_path)
        .ok()
        .and_then(|raw| serde_json::from_str::<BTreeMap<String, DiskIndexEntry>>(&raw).ok())
        .unwrap_or_default()
}

fn apply_custom_title(mut meta: SessionMeta, titles: &BTreeMap<String, String>) -> SessionMeta {
    let custom = titles.get(&meta.id).filter(|s| !s.is_empty()).cloned();
    if let Some(ref ct) = custom {
        meta.title = ct.clone();
    }
    meta.custom_title = custom;
    meta
}

fn is_subagent_header(header: &Value) -> bool {
    if header.get("origin").and_then(|v| v.as_str()) == Some("subagent") {
        return true;
    }
    matches!(header.get("parentSession"), Some(v) if !v.is_null())
}

fn summarize_dir(
    dir: &Path,
    titles: &BTreeMap<String, String>,
    disk_index: &mut BTreeMap<String, DiskIndexEntry>,
    index_dirty: &mut bool,
) -> Option<SessionMeta> {
    let file = log_file_in(dir)?;
    let (mtime_ms, size) = file_mtime_and_size(&file)?;
    let sig = format!("{mtime_ms}:{size}");
    let key = file.to_string_lossy().into_owned();

    if let Some(hit) = disk_index.get(&key) {
        if hit.sig == sig {
            return hit.info.clone().map(|m| apply_custom_title(m, titles));
        }
    }

    // Fast reject subagent sessions from frame 0 alone before full decompression.
    if let Some(fast_hdr) = read_header_fast(&file) {
        if fast_hdr.get("type").and_then(|v| v.as_str()) == Some("session")
            && (fast_hdr
                .get("id")
                .and_then(|v| v.as_str())
                .is_none_or(str::is_empty)
                || is_subagent_header(&fast_hdr))
        {
            disk_index.insert(key, DiskIndexEntry { sig, info: None });
            *index_dirty = true;
            return None;
        }
    }

    let parsed = match read_events(&file) {
        Ok(p) => p,
        Err(_) => {
            disk_index.insert(key, DiskIndexEntry { sig, info: None });
            *index_dirty = true;
            return None;
        }
    };

    let id = parsed
        .header
        .get("id")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    if id.is_empty() || is_subagent_header(&parsed.header) {
        disk_index.insert(key, DiskIndexEntry { sig, info: None });
        *index_dirty = true;
        return None;
    }

    let cwd = parsed
        .header
        .get("cwd")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();

    let mut event_title = String::new();
    let mut turns = 0usize;
    let mut first_prompt = String::new();

    for ev in &parsed.events {
        let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
        match ev_type {
            "session/title" => {
                if let Some(t) = ev
                    .get("data")
                    .and_then(|d| d.get("title"))
                    .and_then(|v| v.as_str())
                {
                    if !t.is_empty() {
                        event_title = t.to_string();
                    }
                }
            }
            "turn/end" => {
                if ev
                    .get("data")
                    .and_then(|d| d.get("reason"))
                    .and_then(|r| r.get("kind"))
                    .and_then(|v| v.as_str())
                    == Some("completed")
                {
                    turns += 1;
                }
            }
            "user/message" => {
                if first_prompt.is_empty()
                    && ev
                        .get("data")
                        .and_then(|d| d.get("source"))
                        .and_then(|s| s.get("kind"))
                        .and_then(|v| v.as_str())
                        == Some("user")
                {
                    if let Some(c) = ev.get("data").and_then(|d| d.get("content")) {
                        let txt = text_of(c);
                        first_prompt = truncate_chars(&txt, 200).to_string();
                    }
                }
            }
            _ => {}
        }
    }

    let title = if !event_title.is_empty() {
        event_title
    } else if !first_prompt.is_empty() {
        truncate_chars(&first_prompt, 40).to_string()
    } else {
        "(untitled)".to_string()
    };

    let file_name = file
        .file_name()
        .map(|n| n.to_string_lossy().into_owned())
        .unwrap_or_default();

    let base_meta = SessionMeta {
        id,
        cwd,
        dir: dir.to_path_buf(),
        file,
        file_name,
        mtime_ms,
        size,
        turns,
        title,
        custom_title: None,
        first_prompt,
    };

    disk_index.insert(
        key,
        DiskIndexEntry {
            sig,
            info: Some(base_meta.clone()),
        },
    );
    *index_dirty = true;

    Some(apply_custom_title(base_meta, titles))
}

pub fn list_sessions(cwd_filter: Option<&Path>, all: bool, limit: usize) -> Vec<SessionMeta> {
    let root = sessions_root();
    if !root.exists() {
        return Vec::new();
    }
    let Ok(projs) = fs::read_dir(&root) else {
        return Vec::new();
    };

    let titles = custom_titles();
    let idx_path = paths().session_index;
    let mut disk_index = load_disk_index(&idx_path);
    let mut index_dirty = false;

    let want_cwd = if all {
        None
    } else {
        cwd_filter.map(normalize_path)
    };

    let mut out = Vec::new();
    let mut live_files = BTreeSet::new();

    for proj in projs.flatten() {
        let pname = proj.file_name();
        if pname.to_string_lossy().starts_with('.') {
            continue;
        }
        if !proj.file_type().is_ok_and(|ft| ft.is_dir()) {
            continue;
        }
        let Ok(entries) = fs::read_dir(proj.path()) else {
            continue;
        };
        for entry in entries.flatten() {
            if !entry.file_type().is_ok_and(|ft| ft.is_dir()) {
                continue;
            }
            if let Some(meta) =
                summarize_dir(&entry.path(), &titles, &mut disk_index, &mut index_dirty)
            {
                live_files.insert(meta.file.to_string_lossy().into_owned());
                if let Some(ref target) = want_cwd {
                    if meta.cwd.is_empty() || normalize_path(Path::new(&meta.cwd)) != *target {
                        continue;
                    }
                }
                out.push(meta);
            }
        }
    }

    let stale_keys: Vec<String> = disk_index
        .iter()
        .filter(|(k, v)| v.info.is_some() && !live_files.contains(*k) && !Path::new(k).exists())
        .map(|(k, _)| k.clone())
        .collect();
    for k in stale_keys {
        disk_index.remove(&k);
        index_dirty = true;
    }

    if index_dirty {
        let _ = write_json_atomic(&idx_path, &disk_index, 0o600);
    }

    out.sort_by(|a, b| b.mtime_ms.cmp(&a.mtime_ms));
    if limit > 0 && out.len() > limit {
        out.truncate(limit);
    }
    out
}

fn event_matches_query(ev: &Value, needle: &str) -> bool {
    let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
    let content = match ev_type {
        "user/message" => {
            if ev
                .get("data")
                .and_then(|d| d.get("source"))
                .and_then(|s| s.get("kind"))
                .and_then(|v| v.as_str())
                != Some("user")
            {
                return false;
            }
            ev.get("data").and_then(|d| d.get("content"))
        }
        "assistant/message" => ev
            .get("data")
            .and_then(|d| d.get("message"))
            .and_then(|m| m.get("content")),
        _ => return false,
    };
    let Some(c) = content else {
        return false;
    };
    text_of(c).to_lowercase().contains(needle)
}

pub fn search_sessions(query: &str, cwd_filter: Option<&Path>) -> Vec<SessionMeta> {
    let needle = query.trim().to_lowercase();
    if needle.is_empty() {
        return Vec::new();
    }
    let sessions = list_sessions(cwd_filter, cwd_filter.is_none(), 0);
    let mut hits = Vec::new();
    for s in sessions {
        if s.title.to_lowercase().contains(&needle)
            || s.first_prompt.to_lowercase().contains(&needle)
        {
            hits.push(s);
            continue;
        }
        if let Ok(parsed) = read_events(&s.file) {
            if parsed.events.iter().any(|ev| event_matches_query(ev, &needle)) {
                hits.push(s);
            }
        }
    }
    hits
}

pub fn find_session(query: &str, cwd_filter: Option<&Path>) -> Option<SessionMeta> {
    let q = query.trim();
    if q.is_empty() {
        return None;
    }

    // Fast path: exact ID folder lookup without scanning every session.
    if let Some(dir) = session_dir_by_id(q) {
        let titles = custom_titles();
        let idx_path = paths().session_index;
        let mut disk_index = load_disk_index(&idx_path);
        let mut dirty = false;
        if let Some(meta) = summarize_dir(&dir, &titles, &mut disk_index, &mut dirty) {
            if dirty {
                let _ = write_json_atomic(&idx_path, &disk_index, 0o600);
            }
            if let Some(cwd) = cwd_filter {
                if !meta.cwd.is_empty() && normalize_path(Path::new(&meta.cwd)) == normalize_path(cwd)
                {
                    return Some(meta);
                }
            } else {
                return Some(meta);
            }
        }
    }

    let all = list_sessions(cwd_filter, cwd_filter.is_none(), 0);
    let ql = q.to_lowercase();
    let words: Vec<&str> = ql.split_whitespace().collect();

    if let Some(hit) = all.iter().find(|s| s.id == q) {
        return Some(hit.clone());
    }
    if let Some(hit) = all.iter().find(|s| s.id.starts_with(q)) {
        return Some(hit.clone());
    }
    if let Some(hit) = all.iter().find(|s| s.title.to_lowercase() == ql) {
        return Some(hit.clone());
    }
    if let Some(hit) = all.iter().find(|s| s.title.to_lowercase().starts_with(&ql)) {
        return Some(hit.clone());
    }
    if let Some(hit) = all.iter().find(|s| {
        s.title.to_lowercase().contains(&ql) || s.first_prompt.to_lowercase().contains(&ql)
    }) {
        return Some(hit.clone());
    }
    if !words.is_empty() {
        if let Some(hit) = all.iter().find(|s| {
            let hay = format!("{} {}", s.title, s.first_prompt).to_lowercase();
            words.iter().all(|w| hay.contains(w))
        }) {
            return Some(hit.clone());
        }
    }

    search_sessions(q, cwd_filter).into_iter().next()
}

fn with_session_lock<T, F>(dir: &Path, f: F) -> Result<T, String>
where
    F: FnOnce() -> Result<T, String>,
{
    fs::create_dir_all(dir).map_err(|e| format!("mkdir {}: {e}", dir.display()))?;
    let _ = fs::set_permissions(dir, fs::Permissions::from_mode(0o700));
    let lock_path = dir.join("session.lock");
    let lock_file = OpenOptions::new()
        .create(true)
        .read(true)
        .write(true)
        .mode(0o600)
        .open(&lock_path)
        .map_err(|e| format!("open {}: {e}", lock_path.display()))?;

    let fd = lock_file.as_raw_fd();
    loop {
        let rc = unsafe { libc::flock(fd, libc::LOCK_EX) };
        if rc == 0 {
            break;
        }
        let err = std::io::Error::last_os_error();
        if err.raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        return Err(format!("flock {}: {err}", lock_path.display()));
    }

    let res = f();
    unsafe {
        libc::flock(fd, libc::LOCK_UN);
    }
    res
}

pub fn create_session_file(
    id: &str,
    cwd: &str,
    provider: &str,
    model: &str,
    mode_preset: &str,
    approval_policy: &str,
) -> Result<PathBuf, String> {
    if !valid_session_id(id) {
        return Err(format!("invalid session id: {id}"));
    }
    let dir = sessions_root().join(project_key(cwd)).join(id);
    fs::create_dir_all(&dir).map_err(|e| format!("mkdir {}: {e}", dir.display()))?;
    let _ = fs::set_permissions(&dir, fs::Permissions::from_mode(0o700));
    if let Some(proj) = dir.parent() {
        let _ = fs::set_permissions(proj, fs::Permissions::from_mode(0o700));
    }

    let file = dir.join("session.v4.jsonl.zstd");
    let ts = now_ms();

    let header = json!({
        "type": "session",
        "version": 4,
        "id": id,
        "createdAt": ts,
        "cwd": cwd,
        "isSeeded": false,
        "delegationDepth": 0
    });
    let mut frame0_line = serde_json::to_string(&header).map_err(|e| e.to_string())?;
    frame0_line.push('\n');
    let frame0 = zstd::stream::encode_all(Cursor::new(frame0_line.as_bytes()), 3)
        .map_err(|e| format!("zstd encode header failed: {e}"))?;

    let init_events = [
        json!({ "type": "permission/preset", "seq": 0, "time": ts, "data": { "preset": mode_preset } }),
        json!({ "type": "sandbox/mode", "seq": 1, "time": ts, "data": { "mode": mode_preset } }),
        json!({ "type": "approval/policy", "seq": 2, "time": ts, "data": { "policy": approval_policy } }),
        json!({ "type": "model/selection", "seq": 3, "time": ts, "data": { "provider": provider, "model": model } }),
    ];
    let mut frame1_text = String::new();
    for ev in &init_events {
        let line = serde_json::to_string(ev).map_err(|e| e.to_string())?;
        frame1_text.push_str(&line);
        frame1_text.push('\n');
    }
    let frame1 = zstd::stream::encode_all(Cursor::new(frame1_text.as_bytes()), 3)
        .map_err(|e| format!("zstd encode initial events failed: {e}"))?;

    let mut content = Vec::with_capacity(frame0.len() + frame1.len());
    content.extend_from_slice(&frame0);
    content.extend_from_slice(&frame1);

    with_session_lock(&dir, || write_atomic(&file, &content, 0o600))?;
    Ok(file)
}

fn is_zstd_session_file(file: &Path) -> bool {
    if file.extension().and_then(|e| e.to_str()) == Some("zstd") {
        return true;
    }
    let Ok(mut f) = File::open(file) else {
        return false;
    };
    let mut magic = [0u8; 4];
    matches!(f.read_exact(&mut magic), Ok(())) && magic == ZSTD_MAGIC
}

pub fn append_event(file: &Path, event: &Value) -> Result<(), String> {
    let dir = file
        .parent()
        .ok_or_else(|| format!("session file has no parent dir: {}", file.display()))?;

    with_session_lock(dir, || {
        let mut line = serde_json::to_string(event).map_err(|e| e.to_string())?;
        line.push('\n');

        let use_zstd = is_zstd_session_file(file);
        let payload = if use_zstd {
            zstd::stream::encode_all(Cursor::new(line.as_bytes()), 3)
                .map_err(|e| format!("zstd encode event failed: {e}"))?
        } else {
            // Repair torn trailing line on plaintext logs before appending.
            if file.exists() {
                let cur = fs::read(file).map_err(|e| format!("read {}: {e}", file.display()))?;
                if !cur.is_empty() && !cur.starts_with(&ZSTD_MAGIC) && !cur.ends_with(b"\n") {
                    let cut = cur.iter().rposition(|&b| b == b'\n').map_or(0, |i| i + 1);
                    let f = OpenOptions::new()
                        .write(true)
                        .open(file)
                        .map_err(|e| format!("open {} for repair: {e}", file.display()))?;
                    f.set_len(cut as u64)
                        .map_err(|e| format!("truncate {}: {e}", file.display()))?;
                }
            }
            line.into_bytes()
        };

        let prev_size = fs::metadata(file).map(|m| m.len()).unwrap_or(0);
        let mut f = OpenOptions::new()
            .create(true)
            .append(true)
            .mode(0o600)
            .open(file)
            .map_err(|e| format!("open {}: {e}", file.display()))?;
        f.write_all(&payload)
            .map_err(|e| format!("append {}: {e}", file.display()))?;
        f.sync_data()
            .map_err(|e| format!("sync {}: {e}", file.display()))?;

        let idx_file = PathBuf::from(format!("{}.idx", file.display()));
        if idx_file.exists() && payload.starts_with(&ZSTD_MAGIC) {
            let seq = event
                .get("seq")
                .or_else(|| event.get("s"))
                .and_then(|v| v.as_u64())
                .unwrap_or(0) as u32;
            let mut rec = [0u8; TRACE_IDX_RECORD_BYTES];
            rec[..8].copy_from_slice(&prev_size.to_le_bytes());
            rec[8..12].copy_from_slice(&(payload.len() as u32).to_le_bytes());
            rec[12..16].copy_from_slice(&seq.to_le_bytes());
            let mut idxf = OpenOptions::new()
                .append(true)
                .mode(0o600)
                .open(&idx_file)
                .map_err(|e| format!("open {}: {e}", idx_file.display()))?;
            idxf.write_all(&rec)
                .map_err(|e| format!("append {}: {e}", idx_file.display()))?;
            let _ = idxf.sync_data();
        }
        Ok(())
    })
}

fn copy_dir_recursive(src: &Path, dst: &Path) -> Result<(), String> {
    fs::create_dir_all(dst).map_err(|e| format!("mkdir {}: {e}", dst.display()))?;
    let _ = fs::set_permissions(dst, fs::Permissions::from_mode(0o700));
    for entry in fs::read_dir(src).map_err(|e| format!("readdir {}: {e}", src.display()))? {
        let entry = entry.map_err(|e| e.to_string())?;
        let from = entry.path();
        let to = dst.join(entry.file_name());
        if entry.file_type().is_ok_and(|ft| ft.is_dir()) {
            copy_dir_recursive(&from, &to)?;
        } else {
            fs::copy(&from, &to).map_err(|e| format!("copy {}: {e}", from.display()))?;
        }
    }
    Ok(())
}

pub fn reanchor_session_cwd(meta: &SessionMeta, new_cwd: &Path) -> Result<SessionMeta, String> {
    let dest_cwd = normalize_path(new_cwd);
    let dest_cwd_str = dest_cwd.to_string_lossy().into_owned();

    with_session_lock(&meta.dir, || {
        let mtime = fs::metadata(&meta.file).and_then(|m| m.modified()).ok();
        let raw = fs::read(&meta.file).map_err(|e| format!("read {}: {e}", meta.file.display()))?;
        let next_buf = rewrite_session_header_cwd(&raw, &dest_cwd_str)?;
        write_atomic(&meta.file, &next_buf, 0o600)?;
        if let Some(mt) = mtime {
            if let Ok(f) = OpenOptions::new().write(true).open(&meta.file) {
                let _ = f.set_modified(mt);
            }
        }
        let idx_file = PathBuf::from(format!("{}.idx", meta.file.display()));
        if idx_file.exists() {
            let _ = fs::remove_file(&idx_file);
        }
        Ok(())
    })?;

    let dest_dir = sessions_root().join(project_key(&dest_cwd_str)).join(&meta.id);
    let mut final_dir = meta.dir.clone();
    let mut final_file = meta.file.clone();
    let file_name = if !meta.file_name.is_empty() {
        meta.file_name.clone()
    } else {
        log_file_in(&meta.dir)
            .and_then(|p| p.file_name().map(|n| n.to_string_lossy().into_owned()))
            .unwrap_or_else(|| "session.v4.jsonl.zstd".to_string())
    };

    if normalize_path(&dest_dir) != normalize_path(&meta.dir) {
        if let Some(parent) = dest_dir.parent() {
            fs::create_dir_all(parent).map_err(|e| format!("mkdir {}: {e}", parent.display()))?;
            let _ = fs::set_permissions(parent, fs::Permissions::from_mode(0o700));
        }
        let old_proj = meta.dir.parent().map(Path::to_path_buf);
        if dest_dir.exists() {
            fs::copy(&meta.file, dest_dir.join(&file_name))
                .map_err(|e| format!("copy {}: {e}", meta.file.display()))?;
            let _ = fs::remove_dir_all(&meta.dir);
        } else if let Err(e) = fs::rename(&meta.dir, &dest_dir) {
            if e.raw_os_error() == Some(libc::EXDEV) {
                copy_dir_recursive(&meta.dir, &dest_dir)?;
                let _ = fs::remove_dir_all(&meta.dir);
            } else {
                return Err(format!("move {}: {e}", meta.dir.display()));
            }
        }
        if let Some(op) = old_proj {
            let _ = fs::remove_dir(op);
        }
        final_dir = dest_dir;
        final_file = final_dir.join(&file_name);
    }

    let (mtime_ms, size) = file_mtime_and_size(&final_file).unwrap_or((meta.mtime_ms, meta.size));
    let cache_idx = paths().session_index;
    if cache_idx.exists() {
        let mut disk_index = load_disk_index(&cache_idx);
        let old_key = meta.file.to_string_lossy().into_owned();
        let new_key = final_file.to_string_lossy().into_owned();
        let removed_old = disk_index.remove(&old_key).is_some();
        let removed_new = disk_index.remove(&new_key).is_some();
        if removed_old || removed_new {
            let _ = write_json_atomic(&cache_idx, &disk_index, 0o600);
        }
    }

    let mut updated = meta.clone();
    updated.cwd = dest_cwd_str;
    updated.dir = final_dir;
    updated.file = final_file;
    updated.file_name = file_name;
    updated.mtime_ms = mtime_ms;
    updated.size = size;
    Ok(updated)
}

fn local_stamp_from_header(header: &Value) -> String {
    let Some(created_val) = header.get("createdAt") else {
        return String::new();
    };
    let dt = if let Some(ms) = created_val.as_i64() {
        DateTime::from_timestamp_millis(ms)
    } else if let Some(s) = created_val.as_str() {
        DateTime::parse_from_rfc3339(s)
            .ok()
            .map(|d| d.with_timezone(&chrono::Utc))
    } else {
        None
    };
    match dt {
        Some(utc) => {
            let local: DateTime<Local> = utc.with_timezone(&Local);
            local.format("%Y-%m-%d %H:%M:%S %Z (UTC%:z)").to_string()
        }
        None => created_val.to_string(),
    }
}

fn resolve_session_ref(id: Option<&str>) -> Result<SessionMeta, String> {
    match id.map(str::trim).filter(|s| !s.is_empty()) {
        Some("last") | None => list_sessions(None, true, 1)
            .into_iter()
            .next()
            .ok_or_else(|| "no sessions found".to_string()),
        Some(q) => find_session(q, None).ok_or_else(|| format!("session not found: {q}")),
    }
}

pub fn export_session(id: &str, json_out: bool) -> Result<String, String> {
    let meta = resolve_session_ref(Some(id))?;
    let parsed = read_events(&meta.file)?;
    if json_out {
        return serde_json::to_string_pretty(&json!({
            "header": parsed.header,
            "events": parsed.events
        }))
        .map_err(|e| e.to_string());
    }

    let mut failed_turns = BTreeSet::new();
    for ev in &parsed.events {
        if ev.get("type").and_then(|v| v.as_str()) == Some("turn/end")
            && ev
                .get("data")
                .and_then(|d| d.get("reason"))
                .and_then(|r| r.get("kind"))
                .and_then(|v| v.as_str())
                != Some("completed")
        {
            if let Some(t) = ev.get("data").and_then(|d| d.get("turn")).and_then(|v| v.as_u64()) {
                failed_turns.insert(t);
            }
        }
    }

    let mut out = vec![
        format!("# {}", meta.title),
        String::new(),
        format!("- session: {}", meta.id),
        format!("- cwd: {}", meta.cwd),
        format!("- started: {}", local_stamp_from_header(&parsed.header)),
        String::new(),
    ];

    let mut current_turn: u64 = 0;
    for ev in &parsed.events {
        let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
        if ev_type == "turn/start" {
            if let Some(t) = ev.get("data").and_then(|d| d.get("turn")).and_then(|v| v.as_u64()) {
                current_turn = t;
            }
        }
        if failed_turns.contains(&current_turn) {
            continue;
        }
        match ev_type {
            "user/message" => {
                if ev
                    .get("data")
                    .and_then(|d| d.get("source"))
                    .and_then(|s| s.get("kind"))
                    .and_then(|v| v.as_str())
                    == Some("user")
                {
                    if let Some(c) = ev.get("data").and_then(|d| d.get("content")) {
                        out.push("## User".to_string());
                        out.push(String::new());
                        out.push(text_of(c));
                        out.push(String::new());
                    }
                }
            }
            "assistant/message" => {
                let msg = ev.get("data").and_then(|d| d.get("message"));
                if let Some(msg) = msg {
                    if let Some(content) = msg.get("content") {
                        let text = text_of(content);
                        if !text.trim().is_empty() {
                            let model = msg
                                .get("source")
                                .and_then(|s| s.get("model"))
                                .and_then(|v| v.as_str())
                                .filter(|s| !s.is_empty());
                            match model {
                                Some(m) => out.push(format!("## Assistant ({m})")),
                                None => out.push("## Assistant".to_string()),
                            }
                            out.push(String::new());
                            out.push(text);
                            out.push(String::new());
                        }
                        if let Some(items) = content.as_array() {
                            for c in items {
                                let ct = c.get("type").and_then(|v| v.as_str()).unwrap_or("");
                                if ct == "toolCall" || ct == "tool_call" {
                                    let name = c
                                        .get("name")
                                        .or_else(|| c.get("toolName"))
                                        .and_then(|v| v.as_str())
                                        .unwrap_or("tool");
                                    let args = c
                                        .get("arguments")
                                        .or_else(|| c.get("input"))
                                        .cloned()
                                        .unwrap_or_else(|| json!({}));
                                    let pretty = serde_json::to_string_pretty(&args)
                                        .unwrap_or_else(|_| "{}".to_string());
                                    out.push(format!("### Tool call: {name}"));
                                    out.push(String::new());
                                    out.push("```json".to_string());
                                    out.push(truncate_chars(&pretty, 4000).to_string());
                                    out.push("```".to_string());
                                    out.push(String::new());
                                }
                            }
                        }
                    }
                }
            }
            "tool/result" => {
                if let Some(m) = ev.get("data").and_then(|d| d.get("message")) {
                    let text = m.get("content").map(text_of).unwrap_or_default();
                    let is_err = m
                        .get("isError")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false);
                    out.push(format!(
                        "### Tool result{}",
                        if is_err { " (error)" } else { "" }
                    ));
                    out.push(String::new());
                    out.push("```".to_string());
                    out.push(truncate_chars(&text, 4000).to_string());
                    out.push("```".to_string());
                    out.push(String::new());
                }
            }
            _ => {}
        }
    }

    Ok(out.join("\n"))
}

#[derive(Clone, Debug, Default, Serialize)]
struct TurnUsageRow {
    turn: usize,
    input: u64,
    output: u64,
    total: u64,
    models: Vec<String>,
}

fn last_stream_usage(stream: Option<&Value>) -> Option<&Value> {
    let arr = stream?.as_array()?;
    for item in arr.iter().rev() {
        let chunk = item.get("chunk")?;
        if chunk.get("type").and_then(|v| v.as_str()) == Some("usage") {
            return chunk.get("usage");
        }
    }
    None
}

pub fn usage_summary(id: Option<&str>, turn: Option<usize>) -> Result<Value, String> {
    let meta = resolve_session_ref(id)?;
    let parsed = read_events(&meta.file)?;

    let mut by_turn: BTreeMap<usize, TurnUsageRow> = BTreeMap::new();
    for ev in &parsed.events {
        let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
        if ev_type != "assistant/message" && ev_type != "assistant/attempt" {
            continue;
        }
        let Some(data) = ev.get("data") else {
            continue;
        };
        let Some(u) = data
            .get("usage")
            .or_else(|| last_stream_usage(data.get("stream")))
        else {
            continue;
        };

        let t_num = data.get("turn").and_then(|v| v.as_u64()).unwrap_or(0) as usize;
        let inp = u.get("inputTokens").and_then(|v| v.as_u64()).unwrap_or(0);
        let outp = u.get("outputTokens").and_then(|v| v.as_u64()).unwrap_or(0);
        let tot = u
            .get("totalTokens")
            .and_then(|v| v.as_u64())
            .unwrap_or(inp + outp);

        let entry = by_turn.entry(t_num).or_insert_with(|| TurnUsageRow {
            turn: t_num,
            ..Default::default()
        });
        entry.input += inp;
        entry.output += outp;
        entry.total += tot;

        if let Some(model) = data
            .get("message")
            .and_then(|m| m.get("source"))
            .and_then(|s| s.get("model"))
            .and_then(|v| v.as_str())
        {
            if !model.is_empty() && !entry.models.iter().any(|m| m == model) {
                entry.models.push(model.to_string());
            }
        }
    }

    let mut turns: Vec<TurnUsageRow> = by_turn.into_values().collect();
    if let Some(filter_turn) = turn {
        turns.retain(|t| t.turn == filter_turn);
        if turns.is_empty() {
            return Err(format!("session {} has no turn {}", meta.id, filter_turn));
        }
    }

    let input_sum: u64 = turns.iter().map(|t| t.input).sum();
    let output_sum: u64 = turns.iter().map(|t| t.output).sum();
    let total_sum: u64 = turns.iter().map(|t| t.total).sum();

    Ok(json!({
        "session_id": meta.id,
        "title": meta.title,
        "turns": turns,
        "input": input_sum,
        "output": output_sum,
        "total": total_sum
    }))
}

fn dir_size(path: &Path) -> u64 {
    let Ok(meta) = fs::symlink_metadata(path) else {
        return 0;
    };
    if meta.file_type().is_symlink() {
        return 0;
    }
    if !meta.is_dir() {
        return meta.len();
    }
    let Ok(entries) = fs::read_dir(path) else {
        return 0;
    };
    let mut sum = 0u64;
    for entry in entries.flatten() {
        sum = sum.saturating_add(dir_size(&entry.path()));
    }
    sum
}

pub fn disk_usage() -> Value {
    let p = paths();
    let h = harness_dir().unwrap_or_else(|| p.harness_home.clone());
    let rows = [
        ("sessions", sessions_root()),
        ("session cache", h.join("storages")),
        ("worktrees", p.home.join("worktrees")),
        ("logs", p.logs.clone()),
        ("cache", p.cache.clone()),
        ("skills", p.user_skills.clone()),
        ("total", p.home.clone()),
    ];
    let items: Vec<Value> = rows
        .into_iter()
        .map(|(area, path)| {
            let bytes = dir_size(&path);
            json!({
                "area": area,
                "path": path.to_string_lossy(),
                "bytes": bytes
            })
        })
        .collect();
    Value::Array(items)
}

#[cfg(test)]
mod tests {
    use super::*;

    struct EnvGuard {
        prev_home: Option<String>,
        prev_store: Option<String>,
    }

    impl EnvGuard {
        fn new(bs_home: &Path, store: Option<&Path>) -> Self {
            let prev_home = env::var("BS_HOME").ok();
            let prev_store = env::var("BS_SESSION_STORE").ok();
            unsafe {
                env::set_var("BS_HOME", bs_home);
                match store {
                    Some(s) => env::set_var("BS_SESSION_STORE", s),
                    None => env::remove_var("BS_SESSION_STORE"),
                }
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

    fn temp_dir(label: &str) -> PathBuf {
        let dir = env::temp_dir().join(format!(
            "bscode-sessions-test-{}-{}-{}",
            label,
            std::process::id(),
            now_ms()
        ));
        let _ = fs::remove_dir_all(&dir);
        fs::create_dir_all(&dir).unwrap();
        dir
    }

    #[test]
    fn project_key_matches_ts() {
        assert_eq!(
            project_key("/Users/alice/src/demo"),
            "--Users-alice-src-demo--"
        );
        assert_eq!(
            project_key("/home/bob/src/demo"),
            "--home-bob-src-demo--"
        );
        assert_eq!(project_key("/"), "--root--");
        assert_eq!(project_key(""), "--root--");
        assert_eq!(project_key("C:\\Users\\a~b"), "--C-Users-a~007Eb--");
        assert_eq!(project_key("a///b::c"), "--a-b-c--");
        let long = format!("/{}", "a".repeat(300));
        let k = project_key(&long);
        assert_eq!(k.len(), 255); // -- + 251 + --
        assert!(k.starts_with("--"));
        assert!(k.ends_with("--"));
    }

    #[test]
    fn sessions_root_respects_env_and_isolation() {
        let _lock = crate::TEST_ENV_LOCK.blocking_lock();
        let tmp = temp_dir("roots");
        let store = tmp.join("custom-store");
        {
            let _g = EnvGuard::new(&tmp, Some(&store));
            assert_eq!(sessions_root(), store);
        }
        {
            let _g = EnvGuard::new(&tmp, None);
            assert_eq!(sessions_root(), tmp.join("harness").join("sessions"));
        }
        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn multi_frame_zstd_decode_and_truncated_tail() {
        let line0 = "{\"type\":\"session\",\"version\":4,\"id\":\"s1\",\"cwd\":\"/tmp/a\"}\n";
        let line1 = "{\"type\":\"user/message\",\"seq\":0,\"data\":{\"source\":{\"kind\":\"user\"},\"content\":[{\"type\":\"text\",\"text\":\"hello\"}]}}\n";
        let line2 = "{\"type\":\"turn/end\",\"seq\":1,\"data\":{\"reason\":{\"kind\":\"completed\"}}}\n";

        let f0 = zstd::stream::encode_all(Cursor::new(line0.as_bytes()), 3).unwrap();
        let f1 = zstd::stream::encode_all(Cursor::new(line1.as_bytes()), 3).unwrap();
        let f2 = zstd::stream::encode_all(Cursor::new(line2.as_bytes()), 3).unwrap();

        let mut combined = Vec::new();
        combined.extend_from_slice(&f0);
        combined.extend_from_slice(&f1);
        combined.extend_from_slice(&f2);

        let decoded = decode_zstd_frames(&combined).unwrap();
        assert_eq!(String::from_utf8(decoded).unwrap(), format!("{line0}{line1}{line2}"));

        // Append a truncated zstd frame at the end -> valid preceding frames must still decode!
        let mut with_truncated = combined.clone();
        with_truncated.extend_from_slice(&f2[..f2.len() / 2]);
        let decoded_trunc = decode_zstd_frames(&with_truncated).unwrap();
        assert_eq!(
            String::from_utf8(decoded_trunc).unwrap(),
            format!("{line0}{line1}{line2}")
        );

        // Append <4-byte partial magic tail after single frame
        let mut with_short_tail = f0.clone();
        with_short_tail.extend_from_slice(&[0x28, 0xb5, 0x2f]);
        let decoded_short = decode_zstd_frames(&with_short_tail).unwrap();
        assert_eq!(String::from_utf8(decoded_short).unwrap(), line0);

        // Plaintext passthrough
        let plain = b"{\"type\":\"session\"}\n";
        assert_eq!(decode_zstd_frames(plain).unwrap(), plain);
        assert!(decode_zstd_frames(&[]).unwrap().is_empty());
    }

    #[test]
    fn rewrite_session_header_cwd_preserves_frames_1_to_n() {
        let line0 = "{\"type\":\"session\",\"version\":4,\"id\":\"abc\",\"cwd\":\"/old/path\"}\n";
        let line1 = "{\"type\":\"permission/preset\",\"seq\":0,\"data\":{\"preset\":\"ask\"}}\n";
        let line2 = "{\"type\":\"turn/end\",\"seq\":1,\"data\":{\"reason\":{\"kind\":\"completed\"}}}\n";

        let f0 = zstd::stream::encode_all(Cursor::new(line0.as_bytes()), 3).unwrap();
        let f1 = zstd::stream::encode_all(Cursor::new(line1.as_bytes()), 3).unwrap();
        let f2 = zstd::stream::encode_all(Cursor::new(line2.as_bytes()), 3).unwrap();

        let mut orig = Vec::new();
        orig.extend_from_slice(&f0);
        orig.extend_from_slice(&f1);
        orig.extend_from_slice(&f2);

        let rewritten = rewrite_session_header_cwd(&orig, "/new/workspace").unwrap();
        let tail_start = rewritten
            .windows(4)
            .enumerate()
            .skip(1)
            .find(|(_, w)| *w == ZSTD_MAGIC)
            .map(|(i, _)| i)
            .unwrap();

        // Frames 1..N must be byte-for-byte identical!
        let mut expected_tail = Vec::new();
        expected_tail.extend_from_slice(&f1);
        expected_tail.extend_from_slice(&f2);
        assert_eq!(&rewritten[tail_start..], expected_tail.as_slice());

        // Decoded header must have updated cwd while keeping all other lines intact.
        let text = String::from_utf8(decode_zstd_frames(&rewritten).unwrap()).unwrap();
        let lines: Vec<&str> = text.lines().collect();
        assert_eq!(lines.len(), 3);
        let hdr: Value = serde_json::from_str(lines[0]).unwrap();
        assert_eq!(hdr["cwd"], "/new/workspace");
        assert_eq!(hdr["id"], "abc");

        // Plaintext .jsonl also works
        let plain = format!("{line0}{line1}");
        let plain_rw = rewrite_session_header_cwd(plain.as_bytes(), "/other").unwrap();
        let plain_str = String::from_utf8(plain_rw).unwrap();
        let p_lines: Vec<&str> = plain_str.lines().collect();
        let p_hdr: Value = serde_json::from_str(p_lines[0]).unwrap();
        assert_eq!(p_hdr["cwd"], "/other");
        assert_eq!(p_lines[1], line1.trim_end());
    }

    #[test]
    fn full_session_lifecycle_crud_export_usage_du() {
        let _lock = crate::TEST_ENV_LOCK.blocking_lock();
        let tmp = temp_dir("lifecycle");
        let store = tmp.join("sessions");
        let work_old = tmp.join("proj-old");
        let work_new = tmp.join("proj-new");
        fs::create_dir_all(&work_old).unwrap();
        fs::create_dir_all(&work_new).unwrap();
        let _g = EnvGuard::new(&tmp, Some(&store));

        let sid = "11111111-2222-4333-8444-555555555555";
        let file = create_session_file(
            sid,
            &work_old.to_string_lossy(),
            "openrouter",
            "poolside/laguna-s-2.1:free",
            "workspace-write",
            "on-request",
        )
        .unwrap();
        assert!(file.exists());
        assert_eq!(
            file.file_name().unwrap().to_str().unwrap(),
            "session.v4.jsonl.zstd"
        );

        let fast_hdr = read_header_fast(&file).unwrap();
        assert_eq!(fast_hdr["type"], "session");
        assert_eq!(fast_hdr["id"], sid);
        assert_eq!(fast_hdr["cwd"], work_old.to_string_lossy().as_ref());

        // Append user prompt, assistant reply with usage, and completed turn
        append_event(
            &file,
            &json!({
                "type": "user/message",
                "seq": 4,
                "time": 1700000001000u64,
                "data": {
                    "source": { "kind": "user" },
                    "content": [{ "type": "text", "text": "Fix the zstd framing bug" }]
                }
            }),
        )
        .unwrap();
        append_event(
            &file,
            &json!({
                "type": "assistant/message",
                "seq": 5,
                "time": 1700000002000u64,
                "data": {
                    "turn": 1,
                    "usage": { "inputTokens": 120, "outputTokens": 45, "totalTokens": 165 },
                    "message": {
                        "role": "assistant",
                        "source": { "model": "poolside/laguna-s-2.1:free" },
                        "content": [{ "type": "text", "text": "Done fixing framing." }]
                    }
                }
            }),
        )
        .unwrap();
        append_event(
            &file,
            &json!({
                "type": "turn/end",
                "seq": 6,
                "time": 1700000003000u64,
                "data": { "turn": 1, "reason": { "kind": "completed" } }
            }),
        )
        .unwrap();

        let parsed = read_events(&file).unwrap();
        assert_eq!(parsed.header["id"], sid);
        assert_eq!(parsed.events.len(), 7); // 4 init + 3 appended

        let listed = list_sessions(Some(&work_old), false, 10);
        assert_eq!(listed.len(), 1);
        assert_eq!(listed[0].id, sid);
        assert_eq!(listed[0].turns, 1);
        assert_eq!(listed[0].first_prompt, "Fix the zstd framing bug");

        // Search and find
        assert!(find_session("11111111", None).is_some());
        assert!(find_session("zstd framing", None).is_some());
        assert_eq!(search_sessions("Done fixing", None).len(), 1);
        assert!(find_session("zstd framing", Some(&work_new)).is_none());

        // Rename
        rename_session(sid, "Custom Framing Fix").unwrap();
        assert_eq!(
            custom_titles().get(sid).map(String::as_str),
            Some("Custom Framing Fix")
        );
        let found = find_session("Custom Framing", None).unwrap();
        assert_eq!(found.title, "Custom Framing Fix");
        assert_eq!(found.custom_title.as_deref(), Some("Custom Framing Fix"));

        // Export markdown & json
        let md = export_session(sid, false).unwrap();
        assert!(md.contains("# Custom Framing Fix"));
        assert!(md.contains("Fix the zstd framing bug"));
        assert!(md.contains("Done fixing framing."));
        let js = export_session(sid, true).unwrap();
        let js_val: Value = serde_json::from_str(&js).unwrap();
        assert_eq!(js_val["header"]["id"], sid);

        // Usage summary
        let usage = usage_summary(Some(sid), Some(1)).unwrap();
        assert_eq!(usage["input"], 120);
        assert_eq!(usage["output"], 45);
        assert_eq!(usage["total"], 165);

        // Disk usage
        let du = disk_usage();
        assert!(du.as_array().unwrap().iter().any(|r| r["area"] == "sessions"));

        // Reanchor cwd (create a dummy .idx to verify it gets removed)
        let idx_path = PathBuf::from(format!("{}.idx", found.file.display()));
        fs::write(&idx_path, b"stale").unwrap();
        let moved = reanchor_session_cwd(&found, &work_new).unwrap();
        assert_eq!(moved.cwd, normalize_path(&work_new).to_string_lossy());
        assert!(!idx_path.exists());
        assert!(!found.dir.exists());
        assert!(moved.file.exists());
        assert_eq!(
            moved.dir,
            store
                .join(project_key(&normalize_path(&work_new).to_string_lossy()))
                .join(sid)
        );

        // Delete session
        delete_session(sid).unwrap();
        assert!(!moved.dir.exists());
        assert!(custom_titles().get(sid).is_none());
        assert!(list_sessions(None, true, 0).is_empty());

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn plaintext_jsonl_fallback_and_read_header_fast() {
        let _lock = crate::TEST_ENV_LOCK.blocking_lock();
        let tmp = temp_dir("plaintext");
        let store = tmp.join("sessions");
        let _g = EnvGuard::new(&tmp, Some(&store));

        let sid = "22222222-3333-4444-8555-666666666666";
        let dir = store.join("--tmp-plain--").join(sid);
        fs::create_dir_all(&dir).unwrap();
        let file = dir.join("session.jsonl");
        let hdr = json!({
            "type": "session",
            "version": 1,
            "id": sid,
            "cwd": "/tmp/plain",
            "createdAt": 1700000000000u64
        });
        fs::write(&file, format!("{}\n{{\"type\":\"torn\"", serde_json::to_string(&hdr).unwrap())).unwrap();

        let fast = read_header_fast(&file).unwrap();
        assert_eq!(fast["id"], sid);

        // append_event repairs torn line on plaintext .jsonl
        append_event(
            &file,
            &json!({
                "type": "user/message",
                "seq": 0,
                "data": { "source": { "kind": "user" }, "content": "hi" }
            }),
        )
        .unwrap();
        let parsed = read_events(&file).unwrap();
        assert_eq!(parsed.events.len(), 1);
        assert_eq!(parsed.events[0]["data"]["content"], "hi");

        let _ = fs::remove_dir_all(&tmp);
    }

    #[test]
    fn skips_subagents_respects_limit_updates_idx_and_fast_header_over_64k() {
        let _lock = crate::TEST_ENV_LOCK.blocking_lock();
        let tmp = temp_dir("edges");
        let store = tmp.join("sessions");
        let _g = EnvGuard::new(&tmp, Some(&store));

        // Subagent session should be excluded by list_sessions
        let sub_dir = store.join("--tmp-x--").join("sub-1");
        fs::create_dir_all(&sub_dir).unwrap();
        let sub_file = sub_dir.join("session.v4.jsonl.zstd");
        let sub_hdr = "{\"type\":\"session\",\"version\":4,\"id\":\"sub-1\",\"cwd\":\"/tmp/x\",\"origin\":\"subagent\",\"parentSession\":\"root-1\"}\n";
        fs::write(
            &sub_file,
            zstd::stream::encode_all(Cursor::new(sub_hdr.as_bytes()), 3).unwrap(),
        )
        .unwrap();

        // Create two root sessions + verify limit=1
        let f1 = create_session_file("root-1", "/tmp/x", "openrouter", "m", "ask", "on-request").unwrap();
        std::thread::sleep(std::time::Duration::from_millis(5));
        let f2 = create_session_file("root-2", "/tmp/x", "openrouter", "m", "ask", "on-request").unwrap();

        let all = list_sessions(None, true, 0);
        assert_eq!(all.len(), 2);
        let limited = list_sessions(None, true, 1);
        assert_eq!(limited.len(), 1);
        assert_eq!(limited[0].id, "root-2");

        // Verify .idx append tracking
        let idx_file = PathBuf::from(format!("{}.idx", f1.display()));
        fs::write(&idx_file, b"").unwrap();
        let before_len = fs::metadata(&f1).unwrap().len();
        append_event(&f1, &json!({ "type": "turn/start", "seq": 42, "data": { "turn": 1 } })).unwrap();
        let after_len = fs::metadata(&f1).unwrap().len();
        let idx_bytes = fs::read(&idx_file).unwrap();
        assert_eq!(idx_bytes.len(), TRACE_IDX_RECORD_BYTES);
        assert_eq!(u64::from_le_bytes(idx_bytes[0..8].try_into().unwrap()), before_len);
        assert_eq!(
            u32::from_le_bytes(idx_bytes[8..12].try_into().unwrap()) as u64,
            after_len - before_len
        );
        assert_eq!(u32::from_le_bytes(idx_bytes[12..16].try_into().unwrap()), 42);

        // Verify read_header_fast works on a file whose total size > 64KB
        let huge_payload = "x".repeat(90_000);
        append_event(
            &f2,
            &json!({ "type": "user/message", "seq": 4, "data": { "source": { "kind": "user" }, "content": huge_payload } }),
        )
        .unwrap();
        let fast = read_header_fast(&f2).unwrap();
        assert_eq!(fast["id"], "root-2");

        let _ = fs::remove_dir_all(&tmp);
    }
}
