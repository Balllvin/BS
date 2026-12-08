use crate::sessions::read_events;
use crate::tools::TodoItem;
use crate::tui::theme::*;
use ratatui::style::{Modifier, Style};
use ratatui::text::{Line, Span};
use serde_json::Value;
use std::collections::BTreeSet;
use std::path::Path;

pub const MAX_ENTRIES: usize = 1024;
pub const MAX_TOOL_OUTPUT_BYTES: usize = 16 * 1024;
pub const SPIN_FRAMES: &[&str] = &["⠋", "⠙", "⠹", "⠸", "⠼", "⠴", "⠦", "⠧", "⠇", "⠏"];

pub fn spinner(tick: usize) -> &'static str {
    SPIN_FRAMES[tick % SPIN_FRAMES.len()]
}

pub fn fmt_duration(ms: u64) -> String {
    let s = ms as f64 / 1000.0;
    if s < 10.0 {
        format!("{:.1}s", (s * 10.0).floor() / 10.0)
    } else if s < 60.0 {
        format!("{}s", s.floor() as u64)
    } else {
        let m = (s / 60.0).floor() as u64;
        if m < 60 {
            format!("{m}m{}s", (s % 60.0).floor() as u64)
        } else {
            format!("{}h{}m", m / 60, m % 60)
        }
    }
}

pub fn fmt_tokens(n: u64) -> String {
    if n < 1000 {
        n.to_string()
    } else if n < 1_000_000 {
        format!("{}K", (n as f64 / 1000.0).round() as u64)
    } else {
        let m = n as f64 / 1_000_000.0;
        let s = format!("{m:.1}");
        format!("{}M", s.strip_suffix(".0").unwrap_or(&s))
    }
}

/// Strip ANSI escapes and control characters so untrusted output never corrupts TUI borders.
pub fn cell_safe(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut chars = s.chars().peekable();
    while let Some(c) = chars.next() {
        if c == '\x1b' {
            match chars.peek().copied() {
                Some('[') => {
                    chars.next();
                    for nc in chars.by_ref() {
                        if ('@'..='~').contains(&nc) {
                            break;
                        }
                    }
                }
                Some(']') => {
                    chars.next();
                    while let Some(nc) = chars.next() {
                        if nc == '\x07' {
                            break;
                        }
                        if nc == '\x1b' && chars.peek() == Some(&'\\') {
                            chars.next();
                            break;
                        }
                    }
                }
                _ => {}
            }
            continue;
        }
        if c == '\t' {
            out.push_str("  ");
            continue;
        }
        if c.is_control() && c != '\n' {
            continue;
        }
        out.push(c);
    }
    out
}

pub fn truncate_output(s: &str) -> String {
    if s.len() <= MAX_TOOL_OUTPUT_BYTES {
        return s.to_string();
    }
    let mut cut = MAX_TOOL_OUTPUT_BYTES;
    while cut > 0 && !s.is_char_boundary(cut) {
        cut -= 1;
    }
    format!(
        "{}\n… [truncated {} bytes]",
        &s[..cut],
        s.len().saturating_sub(cut)
    )
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum NoticeLevel {
    Info,
    Warn,
    Error,
}

#[derive(Clone, Debug)]
pub enum Entry {
    User {
        text: String,
    },
    Assistant {
        text: String,
        open: bool,
    },
    Thought {
        text: String,
        open: bool,
    },
    Tool {
        id: String,
        name: String,
        summary: String,
        running: bool,
        ok: bool,
        output: String,
    },
    Plan {
        items: Vec<TodoItem>,
    },
    Notice {
        text: String,
        level: NoticeLevel,
    },
    Status {
        text: String,
    },
}

impl Entry {
    pub fn kind_name(&self) -> &'static str {
        match self {
            Self::User { .. } => "user",
            Self::Assistant { .. } => "assistant",
            Self::Thought { .. } => "thought",
            Self::Tool { .. } => "tool",
            Self::Plan { .. } => "plan",
            Self::Notice { .. } => "notice",
            Self::Status { .. } => "status",
        }
    }

    pub fn plain_text(&self) -> String {
        match self {
            Self::User { text }
            | Self::Assistant { text, .. }
            | Self::Thought { text, .. }
            | Self::Notice { text, .. }
            | Self::Status { text } => text.clone(),
            Self::Tool { name, summary, output, .. } => {
                format!("{name} {summary}\n{output}")
            }
            Self::Plan { items } => items
                .iter()
                .map(|i| format!("[{}] {}", i.status, i.content))
                .collect::<Vec<_>>()
                .join("\n"),
        }
    }
}

#[derive(Clone, Debug)]
pub struct BlockSpan {
    pub id: String,
    pub start: usize,
    pub end: usize,
    pub toggleable: bool,
    pub kind: &'static str,
}

pub fn push_capped(entries: &mut Vec<Entry>, entry: Entry) {
    entries.push(entry);
    if entries.len() > MAX_ENTRIES {
        let drop_n = entries.len() - MAX_ENTRIES;
        entries.drain(..drop_n);
    }
}

fn wrap_spans(
    spans: Vec<Span<'static>>,
    width: usize,
    first_prefix: Vec<Span<'static>>,
    cont_prefix: Vec<Span<'static>>,
) -> Vec<Line<'static>> {
    let w = width.max(12);
    let prefix_len = |ps: &[Span<'static>]| -> usize {
        ps.iter().map(|s| s.content.chars().count()).sum()
    };
    let mut lines = Vec::new();
    let mut cur = first_prefix.clone();
    let mut cur_w = prefix_len(&first_prefix);
    let cont_w = prefix_len(&cont_prefix);

    for sp in spans {
        let style = sp.style;
        let clean = cell_safe(&sp.content);
        for word in clean.split_inclusive(char::is_whitespace) {
            let ww = word.chars().count();
            if cur_w + ww <= w {
                cur.push(Span::styled(word.to_string(), style));
                cur_w += ww;
                continue;
            }
            if !word.trim().is_empty() && cur_w > cont_w {
                lines.push(Line::from(cur));
                cur = cont_prefix.clone();
                cur_w = cont_w;
            }
            // Hard break long words
            let mut rem = word;
            while !rem.is_empty() {
                let avail = w.saturating_sub(cur_w).max(1);
                let mut take_bytes = rem.len();
                let mut count = 0usize;
                for (idx, ch) in rem.char_indices() {
                    if count == avail {
                        take_bytes = idx;
                        break;
                    }
                    let _ = ch;
                    count += 1;
                }
                let (head, tail) = rem.split_at(take_bytes);
                if !head.is_empty() {
                    cur.push(Span::styled(head.to_string(), style));
                    cur_w += head.chars().count();
                }
                rem = tail;
                if !rem.is_empty() {
                    lines.push(Line::from(cur));
                    cur = cont_prefix.clone();
                    cur_w = cont_w;
                }
            }
        }
    }
    lines.push(Line::from(cur));
    lines
}

pub fn inline_md(text: &str, base: Style) -> Vec<Span<'static>> {
    let mut out = Vec::new();
    let mut rest = text;
    while !rest.is_empty() {
        let bold_idx = rest.find("**");
        let code_idx = rest.find('`');
        let next = match (bold_idx, code_idx) {
            (Some(a), Some(b)) => Some(a.min(b)),
            (Some(a), None) => Some(a),
            (None, Some(b)) => Some(b),
            (None, None) => None,
        };
        let Some(pos) = next else {
            out.push(Span::styled(rest.to_string(), base));
            break;
        };
        if pos > 0 {
            out.push(Span::styled(rest[..pos].to_string(), base));
            rest = &rest[pos..];
        }
        if rest.starts_with("**") {
            if let Some(end) = rest[2..].find("**") {
                out.push(Span::styled(
                    rest[2..2 + end].to_string(),
                    base.add_modifier(Modifier::BOLD),
                ));
                rest = &rest[4 + end..];
                continue;
            }
            out.push(Span::styled("**".to_string(), base));
            rest = &rest[2..];
        } else if rest.starts_with('`') {
            if let Some(end) = rest[1..].find('`') {
                out.push(Span::styled(
                    rest[1..1 + end].to_string(),
                    Style::default().fg(CYAN),
                ));
                rest = &rest[2 + end..];
                continue;
            }
            out.push(Span::styled("`".to_string(), base));
            rest = &rest[1..];
        }
    }
    if out.is_empty() {
        out.push(Span::styled(String::new(), base));
    }
    out
}

pub fn render_markdown(
    text: &str,
    width: usize,
    first_prefix: Vec<Span<'static>>,
    cont_prefix: Vec<Span<'static>>,
    base: Style,
) -> Vec<Line<'static>> {
    let mut out = Vec::new();
    let mut in_fence = false;
    for (idx, raw) in text.split('\n').enumerate() {
        let pre = if idx == 0 { &first_prefix } else { &cont_prefix };
        let trimmed = raw.trim_start();
        if trimmed.starts_with("```") {
            in_fence = !in_fence;
            let mut l = pre.clone();
            let fence_label = if in_fence {
                format!("┌ {}", trimmed.trim_start_matches('`').trim())
            } else {
                "└".to_string()
            };
            l.push(Span::styled(fence_label, fg(GUTTER)));
            out.push(Line::from(l));
            continue;
        }
        if in_fence {
            let mut fp = pre.clone();
            fp.push(Span::styled("│ ", fg(GUTTER)));
            let mut cp = cont_prefix.clone();
            cp.push(Span::styled("│ ", fg(GUTTER)));
            out.extend(wrap_spans(
                vec![Span::styled(
                    raw.replace('\t', "  "),
                    Style::default().fg(FG_DARK).bg(CODE_BG),
                )],
                width,
                fp,
                cp,
            ));
            continue;
        }
        if let Some((hashes, rest)) = trimmed.split_once(' ') {
            if !hashes.is_empty() && hashes.len() <= 6 && hashes.bytes().all(|b| b == b'#') {
                let c = if hashes.len() == 1 { TEAL } else { BLUE };
                out.extend(wrap_spans(
                    vec![Span::styled(rest.to_string(), bold(c))],
                    width,
                    pre.clone(),
                    cont_prefix.clone(),
                ));
                continue;
            }
        }
        if let Some(rest) = trimmed.strip_prefix("> ") {
            let mut fp = pre.clone();
            fp.push(Span::styled("▎ ", fg(GUTTER)));
            let mut cp = cont_prefix.clone();
            cp.push(Span::styled("▎ ", fg(GUTTER)));
            out.extend(wrap_spans(
                inline_md(rest, italic(COMMENT)),
                width,
                fp,
                cp,
            ));
            continue;
        }
        if let Some(rest) = trimmed
            .strip_prefix("- ")
            .or_else(|| trimmed.strip_prefix("* "))
        {
            let mut fp = pre.clone();
            fp.push(Span::styled("• ", fg(DARK5)));
            let mut cp = cont_prefix.clone();
            cp.push(Span::raw("  "));
            out.extend(wrap_spans(inline_md(rest, base), width, fp, cp));
            continue;
        }
        out.extend(wrap_spans(
            inline_md(raw, base),
            width,
            pre.clone(),
            cont_prefix.clone(),
        ));
    }
    out
}

pub fn render_transcript(
    entries: &[Entry],
    width: usize,
    tick: usize,
    expand_all: bool,
    expanded: &BTreeSet<String>,
    selected_block: Option<&str>,
) -> (Vec<Line<'static>>, Vec<BlockSpan>) {
    let w = width.max(24);
    let mut lines: Vec<Line<'static>> = Vec::new();
    let mut spans: Vec<BlockSpan> = Vec::new();

    for (idx, entry) in entries.iter().enumerate() {
        let block_id = format!("{}:{idx}", entry.kind_name());
        let is_sel = selected_block == Some(block_id.as_str());
        let is_open = expand_all || expanded.contains(&block_id);
        let mut block_lines: Vec<Line<'static>> = Vec::new();
        let mut toggleable = false;

        match entry {
            Entry::User { text } => {
                let bg = if is_sel { PROMPT_BORDER_ACTIVE } else { BG_HIGHLIGHT };
                let style = Style::default().fg(FG).bg(bg);
                let fp = vec![Span::styled(" ❯ ", bold(CYAN).bg(bg))];
                let cp = vec![Span::styled("   ", style)];
                for (li, raw) in text.trim().split('\n').enumerate() {
                    let p = if li == 0 { fp.clone() } else { cp.clone() };
                    block_lines.extend(wrap_spans(
                        vec![Span::styled(raw.to_string(), style)],
                        w,
                        p,
                        cp.clone(),
                    ));
                }
            }
            Entry::Assistant { text, open } => {
                let body = text.trim();
                let shown = if body.is_empty() && *open {
                    "…"
                } else {
                    body
                };
                block_lines.extend(render_markdown(
                    shown,
                    w,
                    vec![Span::styled("● ", fg(MAGENTA))],
                    vec![Span::raw("  ")],
                    fg(FG),
                ));
            }
            Entry::Thought { text, open } => {
                toggleable = !text.trim().is_empty();
                let words = text.split_whitespace().count();
                if !is_open {
                    let g = if *open {
                        Span::styled(format!("{} ", spinner(tick)), fg(MAGENTA))
                    } else {
                        Span::styled("✻ ", fg(DARK5))
                    };
                    let label = if *open {
                        format!("Thinking… ({words} words)")
                    } else {
                        format!("Thought ({words} words)")
                    };
                    block_lines.push(Line::from(vec![
                        g,
                        Span::styled(label, italic(DARK5)),
                        Span::styled("  ctrl+o to expand", fg(GUTTER)),
                    ]));
                } else {
                    block_lines.push(Line::from(vec![
                        Span::styled("✻ ", fg(DARK5)),
                        Span::styled("Thinking", italic(DARK5)),
                    ]));
                    for para in text.trim().split('\n') {
                        block_lines.extend(wrap_spans(
                            vec![Span::styled(para.to_string(), italic(DARK5))],
                            w,
                            vec![Span::raw("  ")],
                            vec![Span::raw("  ")],
                        ));
                    }
                }
            }
            Entry::Tool {
                name,
                summary,
                running,
                ok,
                output,
                ..
            } => {
                toggleable = !output.trim().is_empty();
                let glyph = if *running {
                    Span::styled(format!("{} ", spinner(tick)), fg(MAGENTA))
                } else if *ok {
                    Span::styled("✓ ", fg(GREEN))
                } else {
                    Span::styled("✗ ", fg(RED))
                };
                let head = vec![
                    Span::styled(name.clone(), bold(FG)),
                    Span::raw(" "),
                    Span::styled(
                        cell_safe(summary),
                        fg(if summary.contains('/') { ORANGE } else { YELLOW }),
                    ),
                ];
                block_lines.extend(wrap_spans(head, w, vec![glyph], vec![Span::raw("  ")]));
                let trimmed = output.trim_end();
                if !trimmed.is_empty() {
                    let out_lines: Vec<&str> = trimmed.split('\n').collect();
                    let max_show = if is_open {
                        out_lines.len()
                    } else if !*ok {
                        6
                    } else {
                        3
                    };
                    for (oi, ol) in out_lines.iter().take(max_show).enumerate() {
                        let clean = cell_safe(ol);
                        let is_del = clean.starts_with('-') && !clean.starts_with("---");
                        let is_ins = clean.starts_with('+') && !clean.starts_with("+++");
                        let st = if is_del {
                            Style::default().fg(RED).bg(DIFF_DEL_BG)
                        } else if is_ins {
                            Style::default().fg(GREEN).bg(DIFF_INS_BG)
                        } else {
                            fg(COMMENT)
                        };
                        let pre = if oi == 0 { "  ⎿ " } else { "    " };
                        block_lines.extend(wrap_spans(
                            vec![Span::styled(clean, st)],
                            w,
                            vec![Span::styled(pre, fg(GUTTER))],
                            vec![Span::raw("    ")],
                        ));
                    }
                    if out_lines.len() > max_show {
                        block_lines.push(Line::from(vec![
                            Span::styled(
                                format!("    … {} more lines", out_lines.len() - max_show),
                                fg(DARK3),
                            ),
                            Span::styled("  ctrl+o / Enter to expand", fg(GUTTER)),
                        ]));
                    }
                }
            }
            Entry::Plan { items } => {
                block_lines.push(Line::from(vec![
                    Span::styled("☰ ", fg(PLAN)),
                    Span::styled("Plan", bold(PLAN)),
                ]));
                for it in items {
                    let g = match it.status.as_str() {
                        "completed" => Span::styled("  ☒ ", fg(GREEN)),
                        "in_progress" => Span::styled("  ◐ ", fg(MAGENTA)),
                        _ => Span::styled("  ☐ ", fg(DARK5)),
                    };
                    let c = if it.status == "completed" {
                        COMMENT
                    } else {
                        FG_DARK
                    };
                    block_lines.extend(wrap_spans(
                        vec![Span::styled(it.content.clone(), fg(c))],
                        w,
                        vec![g],
                        vec![Span::raw("    ")],
                    ));
                }
            }
            Entry::Notice { text, level } => {
                let (sym, c) = match level {
                    NoticeLevel::Error => ("✗ ", RED),
                    NoticeLevel::Warn => ("! ", YELLOW),
                    NoticeLevel::Info => ("· ", DARK5),
                };
                block_lines.extend(wrap_spans(
                    vec![Span::styled(text.clone(), fg(c))],
                    w,
                    vec![Span::styled(sym, fg(c))],
                    vec![Span::raw("  ")],
                ));
            }
            Entry::Status { text } => {
                block_lines.extend(wrap_spans(
                    vec![Span::styled(text.clone(), fg(COMMENT))],
                    w,
                    Vec::new(),
                    Vec::new(),
                ));
            }
        }

        if is_sel {
            for l in &mut block_lines {
                if let Some(first) = l.spans.first_mut() {
                    first.style = first.style.bg(BG_HIGHLIGHT);
                }
            }
        }

        if !lines.is_empty() {
            lines.push(Line::default());
        }
        let start = lines.len();
        lines.extend(block_lines);
        let end = lines.len();
        spans.push(BlockSpan {
            id: block_id,
            start,
            end,
            toggleable,
            kind: entry.kind_name(),
        });
    }

    (lines, spans)
}

pub fn load_entries_from_session(session_file: &Path) -> Vec<Entry> {
    let Ok(parsed) = read_events(session_file) else {
        return Vec::new();
    };
    let mut out = Vec::new();
    for ev in &parsed.events {
        let ev_type = ev.get("type").and_then(|v| v.as_str()).unwrap_or("");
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
                        let txt = extract_text_val(c);
                        if !txt.trim().is_empty() {
                            push_capped(&mut out, Entry::User { text: txt });
                        }
                    }
                }
            }
            "assistant/message" => {
                if let Some(content) = ev
                    .get("data")
                    .and_then(|d| d.get("message"))
                    .and_then(|m| m.get("content"))
                {
                    let txt = extract_text_val(content);
                    if !txt.trim().is_empty() {
                        push_capped(
                            &mut out,
                            Entry::Assistant {
                                text: txt,
                                open: false,
                            },
                        );
                    }
                }
            }
            "tool/result" => {
                if let Some(m) = ev.get("data").and_then(|d| d.get("message")) {
                    let name = m
                        .get("toolName")
                        .and_then(|v| v.as_str())
                        .unwrap_or("tool")
                        .to_string();
                    let output = m.get("content").map(extract_text_val).unwrap_or_default();
                    let ok = !m
                        .get("isError")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(false);
                    push_capped(
                        &mut out,
                        Entry::Tool {
                            id: m
                                .get("toolCallId")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string(),
                            name,
                            summary: String::new(),
                            running: false,
                            ok,
                            output: truncate_output(&output),
                        },
                    );
                }
            }
            _ => {}
        }
    }
    out
}

fn extract_text_val(v: &Value) -> String {
    match v {
        Value::String(s) => s.clone(),
        Value::Array(arr) => {
            let mut out = String::new();
            for item in arr {
                if item.get("type").and_then(|t| t.as_str()) == Some("text") {
                    if let Some(t) = item.get("text").and_then(|x| x.as_str()) {
                        out.push_str(t);
                    }
                }
            }
            out
        }
        _ => String::new(),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn collapse_and_expand_thought_and_tool() {
        let entries = vec![
            Entry::Thought {
                text: "step one\nstep two".to_string(),
                open: false,
            },
            Entry::Tool {
                id: "t1".into(),
                name: "bash".into(),
                summary: "ls".into(),
                running: false,
                ok: true,
                output: "a\nb\nc\nd\ne".into(),
            },
        ];
        let empty = BTreeSet::new();
        let (collapsed, spans) = render_transcript(&entries, 80, 0, false, &empty, None);
        assert_eq!(spans.len(), 2);
        assert!(spans[0].toggleable);
        assert!(spans[1].toggleable);
        let text_collapsed: String = collapsed
            .iter()
            .map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect::<String>())
            .collect::<Vec<_>>()
            .join("\n");
        assert!(text_collapsed.contains("Thought (4 words)"));
        assert!(text_collapsed.contains("more lines"));

        let (expanded, _) = render_transcript(&entries, 80, 0, true, &empty, None);
        let text_expanded: String = expanded
            .iter()
            .map(|l| l.spans.iter().map(|s| s.content.as_ref()).collect::<String>())
            .collect::<Vec<_>>()
            .join("\n");
        assert!(text_expanded.contains("step one"));
        assert!(!text_expanded.contains("more lines"));
    }

    #[test]
    fn memory_cap_evicts_oldest() {
        let mut entries = Vec::new();
        for i in 0..(MAX_ENTRIES + 50) {
            push_capped(&mut entries, Entry::Status { text: format!("row {i}") });
        }
        assert_eq!(entries.len(), MAX_ENTRIES);
        assert_eq!(entries[0].plain_text(), "row 50");
    }
}
