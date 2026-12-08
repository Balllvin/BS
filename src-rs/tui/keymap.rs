use crate::config::{ModeDef, get_mode, next_mode};
use crate::tools::{ApprovalDecision, ApprovalRequest};
use std::time::{Duration, Instant};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Focus {
    Prompt,
    Chat,
}

#[derive(Clone, Copy, Debug)]
pub struct Binding {
    pub group: &'static str,
    pub keys: &'static str,
    pub action: &'static str,
}

pub const KEYMAP: &[Binding] = &[
    Binding { group: "Essentials", keys: "Enter", action: "send prompt (queues while busy)" },
    Binding { group: "Essentials", keys: "Ctrl+O", action: "expand/collapse thinking & tool blocks" },
    Binding { group: "Essentials", keys: "Tab", action: "move focus between prompt and chat" },
    Binding { group: "Essentials", keys: "Ctrl+C", action: "clear prompt, stop turn, or exit (2x)" },
    Binding { group: "Essentials", keys: "Ctrl+X", action: "stop running turn (or shortcuts when idle)" },
    Binding { group: "Essentials", keys: "Esc", action: "close modal · Esc Esc clears prompt" },
    Binding { group: "Essentials", keys: "Shift+Tab", action: "cycle mode (ask -> plan -> auto -> always-approve)" },
    Binding { group: "Essentials", keys: "Ctrl+P", action: "command palette (/)" },
    Binding { group: "Essentials", keys: "Ctrl+. · F1", action: "shortcuts overlay" },
    Binding { group: "Essentials", keys: "F2", action: "settings" },
    Binding { group: "Essentials", keys: "Ctrl+D", action: "quit (empty prompt)" },
    Binding { group: "Essentials", keys: "Ctrl+Q", action: "quit" },
    Binding { group: "Agents", keys: "Ctrl+\\", action: "dashboard: sessions & subagents" },
    Binding { group: "Chat", keys: "Up/Down · k/j", action: "scroll or select block in chat" },
    Binding { group: "Chat", keys: "Left/Right · h/l", action: "collapse / expand selected block" },
    Binding { group: "Chat", keys: "Enter · o", action: "fold/unfold or open selected block" },
    Binding { group: "Chat", keys: "PgUp/PgDn · Ctrl+U/D", action: "scroll a page / half page" },
    Binding { group: "Chat", keys: "Ctrl+E", action: "show / hide all thinking blocks" },
    Binding { group: "Prompt", keys: "Up / Down", action: "move lines, then prompt history" },
    Binding { group: "Prompt", keys: "\\ + Enter / Shift+Enter", action: "insert newline" },
    Binding { group: "Prompt", keys: "Ctrl+S", action: "stash draft, or restore when empty" },
    Binding { group: "Prompt", keys: "Ctrl+A/E/U/K/W", action: "line start/end, delete before/after/word" },
    Binding { group: "Prompt", keys: "!", action: "run a shell command (!git status)" },
    Binding { group: "Mouse", keys: "wheel", action: "scroll chat or text modal" },
    Binding { group: "Mouse", keys: "click", action: "select/toggle block or focus prompt" },
    Binding { group: "Panels", keys: "Ctrl+T", action: "view current plan" },
    Binding { group: "Panels", keys: "Ctrl+N / Ctrl+R", action: "new session / resume session" },
];

pub const DIALOG_ARM_MS: u64 = 600;
pub const ESC_ESC_MS: u64 = 800;

/// Cycle mode on `Shift+Tab`: `ask -> plan -> auto -> always-approve` (skipping `plan` if `no_plan`).
/// Returns `(next_mode, skip_to_mode_if_declining_always_approve)`.
pub fn cycle_mode(current_id: &str, no_plan: bool) -> (&'static ModeDef, &'static ModeDef) {
    let mut n = next_mode(current_id);
    if no_plan && n.id == "plan" {
        n = next_mode(n.id);
    }
    let mut after = next_mode(n.id);
    if no_plan && after.id == "plan" {
        after = next_mode(after.id);
    }
    (n, after)
}

pub fn prev_char_boundary(s: &str, cursor: usize) -> usize {
    let c = cursor.min(s.len());
    if c == 0 {
        return 0;
    }
    s[..c]
        .char_indices()
        .next_back()
        .map(|(i, _)| i)
        .unwrap_or(0)
}

pub fn next_char_boundary(s: &str, cursor: usize) -> usize {
    let c = cursor.min(s.len());
    if c >= s.len() {
        return s.len();
    }
    c + s[c..].chars().next().map(|ch| ch.len_utf8()).unwrap_or(0)
}

pub fn delete_word_before(text: &str, cursor: usize) -> (String, usize) {
    let c = cursor.min(text.len());
    let before = &text[..c];
    let trimmed_ws = before.trim_end_matches(char::is_whitespace);
    let cut = if trimmed_ws.is_empty() {
        0
    } else {
        trimmed_ws
            .rfind(char::is_whitespace)
            .map(|i| i + 1)
            .unwrap_or(0)
    };
    let mut out = String::with_capacity(text.len() - (c - cut));
    out.push_str(&text[..cut]);
    out.push_str(&text[c..]);
    (out, cut)
}

pub fn delete_line_before(text: &str, cursor: usize) -> (String, usize) {
    let c = cursor.min(text.len());
    let start = text[..c].rfind('\n').map(|i| i + 1).unwrap_or(0);
    let from = if start == c && c > 0 { c - 1 } else { start };
    let mut out = String::with_capacity(text.len() - (c - from));
    out.push_str(&text[..from]);
    out.push_str(&text[c..]);
    (out, from)
}

pub fn visual_rows(text: &str, width: usize) -> Vec<(usize, usize)> {
    let w = width.max(1);
    let mut rows = Vec::new();
    let mut at = 0usize;
    for line in text.split('\n') {
        let chars: Vec<(usize, char)> = line.char_indices().collect();
        if chars.is_empty() {
            rows.push((at, at));
        } else {
            let mut i = 0;
            while i < chars.len() {
                let start = at + chars[i].0;
                let end_idx = (i + w).min(chars.len());
                let end = if end_idx == chars.len() {
                    at + line.len()
                } else {
                    at + chars[end_idx].0 - 1
                };
                rows.push((start, end));
                i = end_idx;
            }
        }
        at += line.len() + 1;
    }
    if rows.is_empty() {
        rows.push((0, 0));
    }
    rows
}

pub fn vertical_move(text: &str, cursor: usize, dir: isize, width: usize) -> Option<usize> {
    let pos = cursor.min(text.len());
    let rows = visual_rows(text, width.max(1));
    let mut cur_row = 0usize;
    while cur_row + 1 < rows.len() && pos > rows[cur_row].1 {
        cur_row += 1;
    }
    let to = cur_row as isize + dir;
    if to < 0 || to as usize >= rows.len() {
        return None;
    }
    let col_chars = text[rows[cur_row].0..pos.min(text.len())].chars().count();
    let target = rows[to as usize];
    let target_slice = &text[target.0..target.1.min(text.len())];
    let mut byte_off = target.0;
    for (idx, (b, _)) in target_slice.char_indices().enumerate() {
        if idx == col_chars {
            return Some(target.0 + b);
        }
        byte_off = target.0 + b;
    }
    if col_chars >= target_slice.chars().count() {
        // Move to end of target row (for last char or end of line)
        let next_pos = if target.1 < text.len() && text.as_bytes().get(target.1) != Some(&b'\n') {
            next_char_boundary(text, target.1)
        } else {
            target.1
        };
        return Some(next_pos.min(text.len()));
    }
    Some(byte_off)
}

pub fn cursor_row(text: &str, cursor: usize, width: usize) -> (usize, usize) {
    let rows = visual_rows(text, width.max(1));
    let pos = cursor.min(text.len());
    let mut i = 0usize;
    while i + 1 < rows.len() && pos > rows[i].1 {
        i += 1;
    }
    (i, rows.len())
}

pub fn prompt_window(top: usize, row: usize, total_rows: usize, height: usize) -> usize {
    let mut t = top;
    if row < t {
        t = row;
    }
    if row >= t + height {
        t = row + 1 - height;
    }
    t.min(total_rows.saturating_sub(height))
}

#[derive(Clone, Debug)]
pub struct HistResult {
    pub input: String,
    pub cursor: usize,
    pub hist_idx: isize,
    pub draft: String,
}

pub fn history_key(
    input: &str,
    cursor: usize,
    hist_idx: isize,
    draft: &str,
    dir_up: bool,
    history: &[String],
    width: usize,
) -> Option<HistResult> {
    if let Some(v) = vertical_move(input, cursor, if dir_up { -1 } else { 1 }, width) {
        return Some(HistResult {
            input: input.to_string(),
            cursor: v,
            hist_idx,
            draft: draft.to_string(),
        });
    }
    if dir_up {
        let browsing = hist_idx >= 0;
        if !browsing && !input.is_empty() && cursor > 0 {
            return Some(HistResult {
                input: input.to_string(),
                cursor: 0,
                hist_idx,
                draft: draft.to_string(),
            });
        }
        let next = hist_idx + 1;
        if next as usize >= history.len() {
            return if browsing && cursor > 0 {
                Some(HistResult {
                    input: input.to_string(),
                    cursor: 0,
                    hist_idx,
                    draft: draft.to_string(),
                })
            } else {
                None
            };
        }
        let entry = history[next as usize].clone();
        let len = entry.len();
        return Some(HistResult {
            input: entry,
            cursor: len,
            hist_idx: next,
            draft: if browsing { draft.to_string() } else { input.to_string() },
        });
    }
    if hist_idx < 0 {
        return if cursor < input.len() {
            Some(HistResult {
                input: input.to_string(),
                cursor: input.len(),
                hist_idx,
                draft: draft.to_string(),
            })
        } else {
            None
        };
    }
    let next = hist_idx - 1;
    let val = if next < 0 {
        draft.to_string()
    } else {
        history[next as usize].clone()
    };
    let len = val.len();
    Some(HistResult {
        input: val,
        cursor: len,
        hist_idx: next,
        draft: if next < 0 { String::new() } else { draft.to_string() },
    })
}

#[derive(Clone, Debug)]
pub struct AlwaysConfirmState {
    pub yes_selected: bool,
    pub from_key: bool,
    pub armed_at: Instant,
}

#[derive(Clone, Debug)]
pub struct PendingHotKey {
    pub ch: char,
    pub expires_at: Instant,
}

#[derive(Clone, Debug)]
pub struct ApprovalDialogState {
    pub req: ApprovalRequest,
    pub selected_idx: usize, // 0=allow once, 1=allow always (if remember), 2=deny
    pub remember_always: bool,
    pub armed_at: Instant,
    pub typed: bool,
    pub note: Option<String>,
    pub pending_hot: Option<PendingHotKey>,
    pub confirm_always: Option<AlwaysConfirmState>,
    pub waiting: usize,
}

impl ApprovalDialogState {
    pub fn new(
        req: ApprovalRequest,
        remember_always: bool,
        default_selected: &str,
        waiting: usize,
        now: Instant,
    ) -> Self {
        let selected_idx = if default_selected.eq_ignore_ascii_case("deny") {
            if remember_always { 2 } else { 1 }
        } else {
            0
        };
        Self {
            req,
            selected_idx,
            remember_always,
            armed_at: now + Duration::from_millis(DIALOG_ARM_MS),
            typed: false,
            note: None,
            pending_hot: None,
            confirm_always: None,
            waiting,
        }
    }

    pub fn option_count(&self) -> usize {
        if self.remember_always { 3 } else { 2 }
    }

    pub fn decision_at(&self, idx: usize) -> ApprovalDecision {
        if self.remember_always {
            match idx {
                0 => ApprovalDecision::AllowOnce,
                1 => ApprovalDecision::AllowAlways,
                _ => ApprovalDecision::Deny,
            }
        } else if idx == 0 {
            ApprovalDecision::AllowOnce
        } else {
            ApprovalDecision::Deny
        }
    }

    pub fn footer_hint(&self, input_empty: bool) -> &'static str {
        if self.confirm_always.is_some() {
            "y / n · or Up/Down then Enter (No is selected) · Esc back · other keys type"
        } else if !input_empty {
            "Enter queues your text (it does not answer) · Esc deny"
        } else if self.typed {
            "you typed: press Up/Down first, then y / a / n or Enter · Esc deny"
        } else if self.remember_always {
            "y (once) / a (always) / n (deny) · Up/Down + Enter · Esc deny · other keys type"
        } else {
            "y (once) / n (deny) · Up/Down + Enter · Esc deny · other keys type"
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ApprovalStep {
    None,
    Resolved(ApprovalDecision),
    TypeIntoPrompt(char),
    TypeStringIntoPrompt(char, char),
    QueuePrompt,
}

impl ApprovalDialogState {
    /// Handle a single printable key under the `approval_key_window_ms` hold window.
    pub fn on_char_key(
        &mut self,
        ch: char,
        input_empty: bool,
        window_ms: u64,
        now: Instant,
    ) -> ApprovalStep {
        let win = Duration::from_millis(window_ms.min(5000));

        // Second-step confirmation for "allow always".
        if let Some(conf) = self.confirm_always.take() {
            let conf_armed = now >= conf.armed_at;
            if let Some(pend) = self.pending_hot.take() {
                // Another key arrived within window: cancel hotkey and fall back to typing into prompt.
                self.typed = true;
                self.note = Some("typing goes to the input box".to_string());
                return if conf.from_key {
                    // Preserve 'a' + pend.ch + ch via note/step; caller prepends 'a' if needed.
                    ApprovalStep::TypeStringIntoPrompt(pend.ch, ch)
                } else {
                    ApprovalStep::TypeStringIntoPrompt(pend.ch, ch)
                };
            }
            if conf_armed && (ch == 'y' || ch == 'n') {
                if win.is_zero() {
                    if ch == 'y' {
                        return ApprovalStep::Resolved(ApprovalDecision::AllowAlways);
                    }
                    self.note = Some("not allowed always".to_string());
                    return ApprovalStep::None;
                }
                self.pending_hot = Some(PendingHotKey {
                    ch,
                    expires_at: now + win,
                });
                self.note = Some(if ch == 'y' {
                    "y: allow always, unless you keep typing".to_string()
                } else {
                    "n: back, unless you keep typing".to_string()
                });
                self.confirm_always = Some(conf);
                return ApprovalStep::None;
            }
            // Any other key cancels confirm and types into prompt (preserving 'a' if opened via 'a').
            self.typed = true;
            self.note = Some("typing goes to the input box".to_string());
            if conf.from_key {
                return ApprovalStep::TypeStringIntoPrompt('a', ch);
            }
            return ApprovalStep::TypeIntoPrompt(ch);
        }

        // If a hotkey was held in window, another key arrived before timeout -> treat BOTH as typed text!
        if let Some(pend) = self.pending_hot.take() {
            self.typed = true;
            self.note = Some("typing goes to the input box".to_string());
            return ApprovalStep::TypeStringIntoPrompt(pend.ch, ch);
        }

        let armed = now >= self.armed_at;
        let fresh = !self.typed && input_empty;
        if fresh && armed {
            let is_hot = matches!(ch, 'y' | 'n') || (ch == 'a' && self.remember_always);
            if is_hot {
                if win.is_zero() {
                    return self.execute_hotkey(ch, now);
                }
                self.pending_hot = Some(PendingHotKey {
                    ch,
                    expires_at: now + win,
                });
                self.note = Some(match ch {
                    'a' => "a: asks \"allow always?\" next, unless you keep typing".to_string(),
                    'y' => "y: allow once, unless you keep typing".to_string(),
                    _ => "n: deny, unless you keep typing".to_string(),
                });
                return ApprovalStep::None;
            }
        }

        self.typed = true;
        self.note = Some("typing goes to the input box".to_string());
        ApprovalStep::TypeIntoPrompt(ch)
    }

    pub fn poll_window(&mut self, now: Instant) -> Option<ApprovalDecision> {
        let pend = self.pending_hot.as_ref()?;
        if now < pend.expires_at {
            return None;
        }
        let ch = self.pending_hot.take()?.ch;
        match self.execute_hotkey(ch, now) {
            ApprovalStep::Resolved(d) => Some(d),
            _ => None,
        }
    }

    pub fn on_enter(&mut self, input_empty: bool, now: Instant) -> ApprovalStep {
        if let Some(pend) = self.pending_hot.take() {
            return self.execute_hotkey(pend.ch, now);
        }
        if let Some(conf) = self.confirm_always.as_ref() {
            if now < conf.armed_at {
                return ApprovalStep::None;
            }
            let yes = conf.yes_selected;
            self.confirm_always = None;
            if yes {
                return ApprovalStep::Resolved(ApprovalDecision::AllowAlways);
            }
            self.note = Some("not allowed always".to_string());
            return ApprovalStep::None;
        }
        if !self.typed && input_empty {
            let dec = self.decision_at(self.selected_idx);
            if dec == ApprovalDecision::AllowAlways {
                self.confirm_always = Some(AlwaysConfirmState {
                    yes_selected: false,
                    from_key: false,
                    armed_at: now + Duration::from_millis(DIALOG_ARM_MS),
                });
                self.note = None;
                return ApprovalStep::None;
            }
            return ApprovalStep::Resolved(dec);
        }
        ApprovalStep::QueuePrompt
    }

    fn execute_hotkey(&mut self, ch: char, now: Instant) -> ApprovalStep {
        if let Some(conf) = self.confirm_always.take() {
            let _ = conf;
            if ch == 'y' {
                return ApprovalStep::Resolved(ApprovalDecision::AllowAlways);
            }
            self.note = Some("not allowed always".to_string());
            return ApprovalStep::None;
        }
        match ch {
            'y' => ApprovalStep::Resolved(ApprovalDecision::AllowOnce),
            'n' => ApprovalStep::Resolved(ApprovalDecision::Deny),
            'a' if self.remember_always => {
                self.confirm_always = Some(AlwaysConfirmState {
                    yes_selected: false,
                    from_key: true,
                    armed_at: now + Duration::from_millis(DIALOG_ARM_MS),
                });
                self.note = None;
                ApprovalStep::None
            }
            _ => ApprovalStep::None,
        }
    }
}

pub fn mode_summary(id: &str) -> &'static ModeDef {
    get_mode(id)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sample_req() -> ApprovalRequest {
        ApprovalRequest {
            tool: "bash".to_string(),
            kind: "shell".to_string(),
            target: "ls -la".to_string(),
            preview: None,
            reasons: vec!["shell command".to_string()],
        }
    }

    #[test]
    fn shift_tab_mode_cycling() {
        let (m1, _) = cycle_mode("ask", false);
        assert_eq!(m1.id, "plan");
        let (m2, _) = cycle_mode("plan", false);
        assert_eq!(m2.id, "auto");
        let (m3, after) = cycle_mode("auto", false);
        assert_eq!(m3.id, "always-approve");
        assert_eq!(after.id, "ask");
        let (m4, _) = cycle_mode("always-approve", false);
        assert_eq!(m4.id, "ask");

        // dont-ask is outside ring and cycles to plan (or auto when no_plan)
        let (m5, _) = cycle_mode("dont-ask", false);
        assert_eq!(m5.id, "plan");
        let (m6, _) = cycle_mode("ask", true);
        assert_eq!(m6.id, "auto");
    }

    #[test]
    fn approval_window_prevents_accidental_fast_typing() {
        let t0 = Instant::now();
        let mut st = ApprovalDialogState::new(sample_req(), true, "allow", 0, t0);
        let armed = t0 + Duration::from_millis(DIALOG_ARM_MS + 10);

        // User types "yes please": 'y' starts 250ms hold, 'e' arrives at +30ms -> both become typed text!
        assert_eq!(st.on_char_key('y', true, 250, armed), ApprovalStep::None);
        assert!(st.pending_hot.is_some());
        assert_eq!(
            st.on_char_key('e', true, 250, armed + Duration::from_millis(30)),
            ApprovalStep::TypeStringIntoPrompt('y', 'e')
        );
        assert!(st.typed);
        assert!(st.pending_hot.is_none());
        assert_eq!(st.poll_window(armed + Duration::from_millis(400)), None);
    }

    #[test]
    fn approval_window_resolves_single_y_after_250ms() {
        let t0 = Instant::now();
        let mut st = ApprovalDialogState::new(sample_req(), true, "allow", 0, t0);
        let armed = t0 + Duration::from_millis(DIALOG_ARM_MS + 10);

        assert_eq!(st.on_char_key('y', true, 250, armed), ApprovalStep::None);
        assert_eq!(st.poll_window(armed + Duration::from_millis(100)), None);
        assert_eq!(
            st.poll_window(armed + Duration::from_millis(260)),
            Some(ApprovalDecision::AllowOnce)
        );
    }

    #[test]
    fn approval_a_requires_second_confirmation() {
        let t0 = Instant::now();
        let mut st = ApprovalDialogState::new(sample_req(), true, "allow", 0, t0);
        let armed = t0 + Duration::from_millis(DIALOG_ARM_MS + 10);

        assert_eq!(st.on_char_key('a', true, 250, armed), ApprovalStep::None);
        assert_eq!(st.poll_window(armed + Duration::from_millis(260)), None);
        assert!(st.confirm_always.is_some());

        // Armed after another 600ms, pressing 'y' + waiting 250ms approves always.
        let armed2 = armed + Duration::from_millis(260 + DIALOG_ARM_MS + 10);
        assert_eq!(st.on_char_key('y', true, 250, armed2), ApprovalStep::None);
        assert_eq!(
            st.poll_window(armed2 + Duration::from_millis(260)),
            Some(ApprovalDecision::AllowAlways)
        );
    }

    #[test]
    fn prompt_editing_and_history_helpers() {
        let (txt, cur) = delete_word_before("hello world ", 12);
        assert_eq!(txt, "hello ");
        assert_eq!(cur, 6);

        let (txt2, cur2) = delete_line_before("line1\nline2", 11);
        assert_eq!(txt2, "line1\n");
        assert_eq!(cur2, 6);

        let hist = vec!["second".to_string(), "first".to_string()];
        let h1 = history_key("draft", 0, -1, "", true, &hist, 40).unwrap();
        assert_eq!(h1.input, "second");
        assert_eq!(h1.hist_idx, 0);
        assert_eq!(h1.draft, "draft");

        let h2 = history_key(&h1.input, h1.cursor, h1.hist_idx, &h1.draft, false, &hist, 40).unwrap();
        assert_eq!(h2.input, "draft");
        assert_eq!(h2.hist_idx, -1);
    }
}
