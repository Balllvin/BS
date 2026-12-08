pub mod commands;
pub mod keymap;
pub mod render;
pub mod theme;
pub mod transcript;

use crate::agent::{AgentEvent, AgentSession, ImageAttachment, load_image_attachment};
use crate::brand::{CHANGELOG_MD, COMMAND, COMMANDS_MD, CREDITS_MD, NAME, README_MD, SECURITY_MD, VERSION};
use crate::config::{
    BsConfig, MODES, ROUTING_VARIANTS, apply_setting, effective_config, get_key,
    get_mode, load_config, paths, preset_for, remove_key, resolve_mode_id, save_config, save_key,
    unset_setting,
};
use crate::llm::LlmErrorCode;
use crate::local_opt::LiveStats;
use crate::models::{context_window_for, models_for, reasoning_for, split_target, wire_model};
use crate::peers::{SyncOptions, probe_peer, sync_sessions_with_peer, sync_single_session_to_peers};
use crate::providers::PRESETS;
use crate::reasoning::resolve_level;
use crate::sandbox::hidden_paths;
use crate::sessions::{
    delete_session, export_session, find_session, list_sessions, rename_session, usage_summary,
};
use crate::subagents::{describe_plan, subagent_plan};
use crate::tools::{ApprovalCallback, ApprovalDecision, ApprovalRequest, list_skills};
use crate::tui::commands::{
    clean_path_token, extract_image_refs, is_exact_command, is_image_ext, parse_slash_line,
    strip_flag,
};
use crate::tui::keymap::{
    ApprovalDialogState, ApprovalStep, DIALOG_ARM_MS, ESC_ESC_MS, Focus, cycle_mode,
    delete_line_before, delete_word_before, history_key, next_char_boundary, prev_char_boundary,
};
use crate::tui::render::{
    DashSessionRow, LayoutGeometry, ModalKind, PickItem, RenderView,
    build_dropdown_rows, format_help_lines, render_ui,
};
use crate::tui::theme::*;
use crate::tui::transcript::{
    Entry, NoticeLevel, cell_safe, load_entries_from_session, push_capped, truncate_output,
};
use crate::update::startup_notice;
use crossterm::event::{
    DisableMouseCapture, EnableMouseCapture, Event, EventStream, KeyCode, KeyEvent, KeyEventKind,
    KeyModifiers, MouseButton, MouseEvent, MouseEventKind,
};
use crossterm::execute;
use crossterm::terminal::{
    EnterAlternateScreen, LeaveAlternateScreen, disable_raw_mode, enable_raw_mode,
};
use futures_util::StreamExt;
use ratatui::backend::CrosstermBackend;
use ratatui::text::{Line, Span};
use ratatui::{Terminal, TerminalOptions, Viewport};
use std::collections::BTreeSet;
use std::fs;
use std::io::{self, Write};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::sync::Arc;
use std::time::{Duration, Instant};
use tokio::sync::{mpsc, oneshot};
use tokio::task::JoinHandle;

#[derive(Clone, Debug, Default)]
pub struct TuiOpts {
    pub fullscreen: bool,
    pub mouse: bool,
    pub ascii: bool,
    pub no_plan: bool,
    pub no_auto_update: bool,
    pub initial_prompt: Option<String>,
    pub initial_images: Vec<ImageAttachment>,
}

struct TerminalGuard {
    fullscreen: bool,
    mouse_on: bool,
}

impl TerminalGuard {
    fn set_mouse(&mut self, on: bool) {
        if !self.fullscreen || self.mouse_on == on {
            return;
        }
        let mut out = io::stdout();
        if on {
            let _ = execute!(out, EnableMouseCapture);
        } else {
            let _ = execute!(out, DisableMouseCapture);
        }
        self.mouse_on = on;
    }
}

impl Drop for TerminalGuard {
    fn drop(&mut self) {
        let mut out = io::stdout();
        if self.mouse_on {
            let _ = execute!(out, DisableMouseCapture);
        }
        if self.fullscreen {
            let _ = execute!(out, LeaveAlternateScreen);
        }
        let _ = disable_raw_mode();
        let _ = out.flush();
    }
}

#[derive(Clone, Debug)]
struct QueuedPrompt {
    text: String,
    images: Vec<ImageAttachment>,
}

#[derive(Clone)]
enum PickerAction {
    ModeSwitch { skip_to: Option<String> },
    PickMode,
    PickModel { provider: String, session_only: bool },
    PickProvider,
    PickEffort { session_only: bool },
    PickVariant { project: bool },
    PickResume,
    PickDelete { session_id: String },
    PickLogout { provider: String },
    PickSettings,
    PickDashboard,
}

#[derive(Clone)]
enum InputAction {
    RenameSession { session_id: String },
    Fallback { project: bool },
    LoginKey { provider: String },
    CustomModel { provider: String, session_only: bool },
    CustomProviderName,
    CustomProviderUrl { name: String },
}

enum BgResult {
    UpdateNotice(Option<String>),
    ModalLines { title: String, lines: Vec<Line<'static>> },
    Notice { text: String, level: NoticeLevel },
}

struct RunningTurn {
    cancel_tx: Option<oneshot::Sender<()>>,
    handle: JoinHandle<(AgentSession, Option<Result<crate::agent::TurnOutcome, (LlmErrorCode, String)>>)>,
    started_at: Instant,
}

pub struct TuiState {
    pub cfg: BsConfig,
    pub cwd: PathBuf,
    pub branch: String,
    pub opts: TuiOpts,
    pub session: Option<AgentSession>,
    pub session_id: String,
    pub session_file: PathBuf,
    pub transport_label: String,
    pub stats: LiveStats,
    pub total_prompt_tokens: u64,
    pub total_completion_tokens: u64,
    pub turns: usize,
    pub entries: Vec<Entry>,
    pub expanded: BTreeSet<String>,
    pub expand_all: bool,
    pub focus: Focus,
    pub selected_block: Option<String>,
    pub scroll_from_bottom: usize,
    pub input: String,
    pub cursor: usize,
    pub history: Vec<String>,
    pub hist_idx: isize,
    pub hist_draft: String,
    pub stash: Option<String>,
    pub pending_images: Vec<ImageAttachment>,
    queue: Vec<QueuedPrompt>,
    pub queue_idx: isize,
    pub dropdown_idx: usize,
    pub modal: Option<ModalKind>,
    picker_action: Option<PickerAction>,
    input_action: Option<InputAction>,
    pub modal_armed_at: Option<Instant>,
    pub pending_approvals: Vec<(ApprovalRequest, oneshot::Sender<ApprovalDecision>)>,
    pub active_approval_tx: Option<oneshot::Sender<ApprovalDecision>>,
    pub toast: Option<(String, Instant)>,
    pub last_ctrl_c: Option<Instant>,
    pub last_esc: Option<Instant>,
    pub tick: usize,
    pub screen_minimal: bool,
    pub session_pin_model: bool,
    pub session_pin_effort: bool,
    pub allowed_tools: Option<Vec<String>>,
    pub disallowed_tools: Vec<String>,
    pub approval_cb: ApprovalCallback,
    pub should_quit: bool,
    pub mouse_active: bool,
    pub geom: LayoutGeometry,
    pub dash_sessions: Vec<DashSessionRow>,
    running: Option<RunningTurn>,
    ev_tx: mpsc::UnboundedSender<AgentEvent>,
    bg_tx: mpsc::UnboundedSender<BgResult>,
}

impl TuiState {
    pub fn notice(&mut self, text: impl Into<String>, level: NoticeLevel) {
        push_capped(
            &mut self.entries,
            Entry::Notice {
                text: text.into(),
                level,
            },
        );
    }

    pub fn flash(&mut self, text: impl Into<String>) {
        self.toast = Some((text.into(), Instant::now() + Duration::from_millis(2500)));
    }

    fn sync_from_session(&mut self, sess: &AgentSession) {
        self.session_id = sess.session_id.clone();
        self.session_file = sess.session_file.clone();
        self.cfg = sess.cfg.clone();
        self.transport_label = sess.transport_label.clone();
        self.stats = sess.last_stats.clone();
        self.total_prompt_tokens = sess.total_prompt_tokens;
        self.total_completion_tokens = sess.total_completion_tokens;
        self.turns = sess.turns;
    }

    fn is_busy(&self) -> bool {
        self.running.is_some()
    }

    fn open_text_modal(&mut self, title: impl Into<String>, lines: Vec<Line<'static>>) {
        self.modal = Some(ModalKind::Text {
            title: title.into(),
            lines,
            offset: 0,
        });
        self.picker_action = None;
        self.input_action = None;
    }

    fn open_picker(
        &mut self,
        title: impl Into<String>,
        body: Option<String>,
        items: Vec<PickItem>,
        index: usize,
        action: PickerAction,
        armed: bool,
        dashboard: bool,
    ) {
        self.modal = Some(ModalKind::Picker {
            title: title.into(),
            body,
            items,
            index,
            dashboard,
        });
        self.picker_action = Some(action);
        self.input_action = None;
        self.modal_armed_at = if armed {
            Some(Instant::now() + Duration::from_millis(DIALOG_ARM_MS))
        } else {
            None
        };
    }

    fn open_input(
        &mut self,
        title: impl Into<String>,
        body: Vec<String>,
        hint: impl Into<String>,
        value: impl Into<String>,
        secret: bool,
        action: InputAction,
    ) {
        self.modal = Some(ModalKind::Input {
            title: title.into(),
            body,
            hint: hint.into(),
            value: value.into(),
            secret,
            error: None,
            busy: false,
        });
        self.input_action = Some(action);
        self.picker_action = None;
    }

    fn push_approval(&mut self, req: ApprovalRequest, resp_tx: oneshot::Sender<ApprovalDecision>) {
        if let Some(ModalKind::Approval(ref mut st)) = self.modal {
            self.pending_approvals.push((req, resp_tx));
            st.waiting = self.pending_approvals.len();
            return;
        }
        let st = ApprovalDialogState::new(
            req,
            self.cfg.remember_tool_approvals,
            &self.cfg.default_selected_permission,
            self.pending_approvals.len(),
            Instant::now(),
        );
        self.active_approval_tx = Some(resp_tx);
        self.modal = Some(ModalKind::Approval(st));
    }

    fn resolve_approval(&mut self, decision: ApprovalDecision) {
        if let Some(tx) = self.active_approval_tx.take() {
            let _ = tx.send(decision);
        }
        if !self.pending_approvals.is_empty() {
            let (req, tx) = self.pending_approvals.remove(0);
            let st = ApprovalDialogState::new(
                req,
                self.cfg.remember_tool_approvals,
                &self.cfg.default_selected_permission,
                self.pending_approvals.len(),
                Instant::now(),
            );
            self.active_approval_tx = Some(tx);
            self.modal = Some(ModalKind::Approval(st));
        } else {
            self.modal = None;
        }
    }

    fn cancel_turn(&mut self) {
        if let Some(mut rt) = self.running.take() {
            if let Some(tx) = rt.cancel_tx.take() {
                let _ = tx.send(());
            }
            self.queue.clear();
            self.queue_idx = -1;
            self.settle_running_tools();
            self.flash("stopping the turn");
            // Spawn recovery of the cancelled handle so we get AgentSession back if needed,
            // or await it briefly in the loop via a blocking wait.
            // Actually wait synchronously for tiny cancellation drop:
            if let Ok((sess, _)) = tokio::task::block_in_place(|| {
                tokio::runtime::Handle::current().block_on(rt.handle)
            }) {
                self.sync_from_session(&sess);
                self.session = Some(sess);
            }
        }
    }

    fn settle_running_tools(&mut self) {
        for e in &mut self.entries {
            if let Entry::Tool { running, ok, output, .. } = e {
                if *running {
                    *running = false;
                    *ok = false;
                    if output.is_empty() {
                        *output = "interrupted".to_string();
                    }
                }
            }
        }
        for e in &mut self.entries {
            match e {
                Entry::Assistant { open, .. } | Entry::Thought { open, .. } => *open = false,
                _ => {}
            }
        }
    }

    fn start_turn(&mut self, text: String, images: Vec<ImageAttachment>) {
        if self.running.is_some() {
            self.queue.push(QueuedPrompt { text, images });
            self.notice(
                "queued behind running turn · Enter on empty prompt or Ctrl+O sends next",
                NoticeLevel::Info,
            );
            return;
        }
        let Some(mut sess) = self.session.take() else {
            self.notice("session unavailable; restarting...", NoticeLevel::Warn);
            return;
        };
        push_capped(&mut self.entries, Entry::User { text: text.clone() });
        self.scroll_from_bottom = 0;
        let ev_tx = self.ev_tx.clone();
        let (cancel_tx, cancel_rx) = oneshot::channel();
        let handle = tokio::spawn(async move {
            let res = tokio::select! {
                r = sess.send_turn(&text, &images, Some(ev_tx)) => Some(r),
                _ = cancel_rx => None,
            };
            (sess, res)
        });
        self.running = Some(RunningTurn {
            cancel_tx: Some(cancel_tx),
            handle,
            started_at: Instant::now(),
        });
    }

    fn persist_config(&self) {
        let mut saved = load_config();
        if !self.session_pin_model {
            saved.provider = self.cfg.provider.clone();
            saved.model = self.cfg.model.clone();
        }
        if !self.session_pin_effort {
            saved.effort = self.cfg.effort.clone();
        }
        saved.mode = self.cfg.mode.clone();
        saved.providers = self.cfg.providers.clone();
        saved.openrouter_models = self.cfg.openrouter_models.clone();
        let _ = save_config(&saved);
    }

    fn apply_mode_immediate(&mut self, mode_id: &str, left_plan: bool) {
        let m = *get_mode(mode_id);
        self.cfg.mode = m.id.to_string();
        if let Some(ref mut sess) = self.session {
            sess.set_mode(m);
        }
        self.persist_config();
        if left_plan {
            self.notice(
                format!("plan mode exited (confirmed) -> {}: {}", m.label, m.blurb),
                NoticeLevel::Info,
            );
        } else {
            self.notice(format!("mode -> {}: {}", m.label, m.blurb), NoticeLevel::Info);
        }
    }

    fn request_mode_switch(&mut self, target_id: &str, skip_to: Option<&str>) {
        let target = get_mode(target_id);
        if target.id == self.cfg.mode {
            self.apply_mode_immediate(target.id, false);
            return;
        }
        let from_plan = self.cfg.mode == "plan" && target.id != "plan";
        let danger = target.id == "always-approve";
        if !from_plan && !danger {
            self.apply_mode_immediate(target.id, false);
            return;
        }
        let cur = get_mode(&self.cfg.mode);
        let mut items = vec![PickItem {
            label: format!("No, stay in {}", cur.label),
            value: "no".to_string(),
            hint: if from_plan {
                "read-only; keep planning".to_string()
            } else {
                cur.blurb.to_string()
            },
            group: false,
        }];
        let mut skip_str = None;
        if danger {
            if let Some(sk) = skip_to {
                if sk != self.cfg.mode {
                    let sm = get_mode(sk);
                    skip_str = Some(sm.id.to_string());
                    items.push(PickItem {
                        label: format!("Skip to {}", sm.label),
                        value: format!("skip:{}", sm.id),
                        hint: sm.blurb.to_string(),
                        group: false,
                    });
                }
            }
        }
        items.push(PickItem {
            label: format!("Yes, switch to {}", target.label),
            value: format!("yes:{}", target.id),
            hint: if danger {
                "full access: commands run unsandboxed without asking".to_string()
            } else {
                "the agent can act on the plan".to_string()
            },
            group: false,
        });
        let title = if danger {
            "Switch to ALWAYS-APPROVE? Commands run unsandboxed and nothing asks first.".to_string()
        } else {
            format!("Leave plan mode for {}? ({})", target.label, target.blurb)
        };
        self.open_picker(
            title,
            None,
            items,
            0, // No is preselected
            PickerAction::ModeSwitch { skip_to: skip_str },
            true,
            false,
        );
    }

    fn switch_model(&mut self, provider: &str, model: &str, session_only: bool) {
        self.session_pin_model = session_only;
        self.cfg.provider = provider.to_string();
        self.cfg.model = model.to_string();
        if let Some(ref mut sess) = self.session {
            sess.set_model(provider, model);
        }
        self.persist_config();
        let wired = wire_model(provider, model, &self.cfg.model_variant);
        let scope = if session_only {
            " (this session only)"
        } else {
            " (saved as default)"
        };
        self.notice(format!("model -> {provider}:{wired}{scope}"), NoticeLevel::Info);
    }

    fn switch_effort(&mut self, effort: &str, session_only: bool) {
        let norm = if effort == "default" { "" } else { effort };
        let spec = reasoning_for(&self.cfg.provider, &self.cfg.model, &self.cfg);
        if !norm.is_empty() {
            if let Err(e) = resolve_level(&spec, norm) {
                self.notice(format!("{}: {e}", self.cfg.model), NoticeLevel::Warn);
                return;
            }
        }
        self.session_pin_effort = session_only;
        self.cfg.effort = norm.to_string();
        if let Some(ref mut sess) = self.session {
            sess.set_effort(norm);
        }
        self.persist_config();
        let lbl = if norm.is_empty() { "default" } else { norm };
        let scope = if session_only {
            " (this session only)"
        } else {
            " (saved as default)"
        };
        self.notice(format!("reasoning effort -> {lbl}{scope}"), NoticeLevel::Info);
    }

    fn restart_fresh(&mut self, resume_id: Option<&str>) {
        if self.is_busy() {
            self.cancel_turn();
        }
        if let Some(mut old) = self.session.take() {
            tokio::task::block_in_place(|| {
                tokio::runtime::Handle::current().block_on(old.shutdown());
            });
        }
        self.entries.clear();
        self.expanded.clear();
        self.selected_block = None;
        self.scroll_from_bottom = 0;
        self.stats = LiveStats::default();
        self.total_prompt_tokens = 0;
        self.total_completion_tokens = 0;
        self.turns = 0;

        if let Some(id) = resume_id {
            if let Some(meta) = find_session(id, None) {
                self.entries = load_entries_from_session(&meta.file);
            }
        }

        let cfg_clone = self.cfg.clone();
        let cwd_clone = self.cwd.clone();
        let allow = self.allowed_tools.clone();
        let disallow = self.disallowed_tools.clone();
        let cb = Some(self.approval_cb.clone());
        let res = tokio::task::block_in_place(|| {
            tokio::runtime::Handle::current().block_on(AgentSession::start(
                cwd_clone,
                cfg_clone,
                resume_id,
                allow,
                disallow,
                cb,
            ))
        });
        match res {
            Ok(sess) => {
                self.sync_from_session(&sess);
                let sid = sess.session_id.clone();
                self.session = Some(sess);
                if resume_id.is_some() {
                    self.notice(format!("resumed session {sid}"), NoticeLevel::Info);
                }
            }
            Err(e) => {
                self.notice(format!("failed to start session: {e}"), NoticeLevel::Error);
            }
        }
    }

    fn open_mode_picker(&mut self) {
        let items: Vec<PickItem> = MODES
            .iter()
            .map(|m| PickItem {
                label: m.label.to_string(),
                value: m.id.to_string(),
                hint: m.blurb.to_string(),
                group: false,
            })
            .collect();
        let idx = MODES.iter().position(|m| m.id == self.cfg.mode).unwrap_or(0);
        self.open_picker(
            "Mode (Shift+Tab cycles)",
            None,
            items,
            idx,
            PickerAction::PickMode,
            false,
            false,
        );
    }

    fn open_model_picker(&mut self, provider: &str, session_only: bool) {
        let mut items = Vec::new();
        for m in models_for(provider, &self.cfg) {
            items.push(PickItem {
                label: m.id.clone(),
                value: format!("{provider}\0{}", m.id),
                hint: format!("{}k ctx{}", m.context_window / 1000, if m.vision { " · vision" } else { "" }),
                group: false,
            });
        }
        let mut others: Vec<String> = std::iter::once("openrouter".to_string())
            .chain(self.cfg.providers.keys().cloned())
            .filter(|p| p != provider)
            .collect();
        others.dedup();
        for p in others {
            for m in models_for(&p, &self.cfg) {
                items.push(PickItem {
                    label: m.id.clone(),
                    value: format!("{p}\0{}", m.id),
                    hint: format!("via {p}"),
                    group: false,
                });
            }
        }
        items.push(PickItem {
            label: "Other model id...".to_string(),
            value: "__other".to_string(),
            hint: "enter any model id".to_string(),
            group: false,
        });
        let idx = items
            .iter()
            .position(|it| it.value == format!("{provider}\0{}", self.cfg.model))
            .unwrap_or(0);
        self.open_picker(
            format!("Model · {provider}{}", if session_only { " (this session)" } else { "" }),
            None,
            items,
            idx,
            PickerAction::PickModel {
                provider: provider.to_string(),
                session_only,
            },
            false,
            false,
        );
    }

    fn open_provider_picker(&mut self) {
        let mut items = Vec::new();
        let mut names = vec!["openrouter".to_string()];
        for k in self.cfg.providers.keys() {
            if k != "openrouter" {
                names.push(k.clone());
            }
        }
        for p in &names {
            let has_k = get_key(p, &self.cfg).is_some();
            let base = if p == "openrouter" {
                "https://openrouter.ai/api/v1".to_string()
            } else {
                self.cfg
                    .providers
                    .get(p)
                    .map(|pc| pc.base_url.clone())
                    .unwrap_or_default()
            };
            items.push(PickItem {
                label: p.clone(),
                value: p.clone(),
                hint: format!("{} · {}", base, if has_k { "key ready" } else { "no key" }),
                group: false,
            });
        }
        items.push(PickItem {
            label: "Add custom OpenAI-compatible URL...".to_string(),
            value: "__add_url".to_string(),
            hint: "add a new endpoint".to_string(),
            group: false,
        });
        for pr in PRESETS {
            if !self.cfg.providers.contains_key(pr.name) {
                items.push(PickItem {
                    label: format!("Add preset: {}", pr.name),
                    value: format!("__preset:{}", pr.name),
                    hint: pr.base_url.to_string(),
                    group: false,
                });
            }
        }
        let idx = names.iter().position(|p| p == &self.cfg.provider).unwrap_or(0);
        self.open_picker(
            "Providers",
            None,
            items,
            idx,
            PickerAction::PickProvider,
            false,
            false,
        );
    }

    fn open_effort_picker(&mut self, session_only: bool) {
        let spec = reasoning_for(&self.cfg.provider, &self.cfg.model, &self.cfg);
        if spec.levels.is_empty() {
            self.notice(
                format!("{} takes no reasoning effort levels", self.cfg.model),
                NoticeLevel::Info,
            );
            return;
        }
        let mut choices = vec!["".to_string()];
        choices.extend(spec.levels);
        let items: Vec<PickItem> = choices
            .iter()
            .map(|e| PickItem {
                label: if e.is_empty() { "default".to_string() } else { e.clone() },
                value: e.clone(),
                hint: String::new(),
                group: false,
            })
            .collect();
        let idx = choices.iter().position(|e| e == &self.cfg.effort).unwrap_or(0);
        self.open_picker(
            format!("Reasoning effort · {}", self.cfg.model),
            None,
            items,
            idx,
            PickerAction::PickEffort { session_only },
            false,
            false,
        );
    }

    fn open_settings_modal(&mut self) {
        let mode = get_mode(&self.cfg.mode);
        let items = vec![
            PickItem {
                label: "API key (login)".to_string(),
                value: "login".to_string(),
                hint: format!(
                    "{}: {}",
                    self.cfg.provider,
                    if get_key(&self.cfg.provider, &self.cfg).is_some() {
                        "set"
                    } else {
                        "not set"
                    }
                ),
                group: false,
            },
            PickItem {
                label: "Provider".to_string(),
                value: "provider".to_string(),
                hint: self.cfg.provider.clone(),
                group: false,
            },
            PickItem {
                label: "Model".to_string(),
                value: "model".to_string(),
                hint: self.cfg.model.clone(),
                group: false,
            },
            PickItem {
                label: "Permission mode".to_string(),
                value: "mode".to_string(),
                hint: format!("{} ({})", mode.id, preset_for(mode, &self.cfg.sandbox).as_str()),
                group: false,
            },
            PickItem {
                label: "Reasoning effort".to_string(),
                value: "effort".to_string(),
                hint: if self.cfg.effort.is_empty() {
                    "default".to_string()
                } else {
                    self.cfg.effort.clone()
                },
                group: false,
            },
            PickItem {
                label: "OpenRouter variant".to_string(),
                value: "variant".to_string(),
                hint: if self.cfg.model_variant.is_empty() {
                    "off".to_string()
                } else {
                    self.cfg.model_variant.clone()
                },
                group: false,
            },
            PickItem {
                label: "Fallback models".to_string(),
                value: "fallback".to_string(),
                hint: self
                    .cfg
                    .fallback_models
                    .as_ref()
                    .map(|v| if v.is_empty() { "none".into() } else { v.join(", ") })
                    .unwrap_or_else(|| "default".into()),
                group: false,
            },
            PickItem {
                label: "Tool network".to_string(),
                value: "network".to_string(),
                hint: if self.cfg.tool_network {
                    "ALLOWED (Enter blocks)".to_string()
                } else {
                    "blocked (Enter allows)".to_string()
                },
                group: false,
            },
            PickItem {
                label: "Thinking blocks".to_string(),
                value: "thinking".to_string(),
                hint: if self.expand_all { "expanded".into() } else { "collapsed".into() },
                group: false,
            },
            PickItem {
                label: "Close".to_string(),
                value: "close".to_string(),
                hint: tildify(&paths().config),
                group: false,
            },
        ];
        self.open_picker(
            format!("Settings · {}", tildify(&paths().config)),
            None,
            items,
            0,
            PickerAction::PickSettings,
            false,
            false,
        );
    }

    fn open_dashboard(&mut self) {
        let saved = list_sessions(None, true, 30);
        self.dash_sessions = saved
            .iter()
            .filter(|s| s.id != self.session_id)
            .map(|s| DashSessionRow {
                id: s.id.clone(),
                title: s.title.clone(),
                cwd: tildify(Path::new(&s.cwd)),
                age: format!("{}t", s.turns),
            })
            .collect();
        let mut items = vec![
            PickItem {
                label: "+ New session".to_string(),
                value: "new".to_string(),
                hint: tildify(&self.cwd),
                group: false,
            },
            PickItem {
                label: "Resume in current folder".to_string(),
                value: "resume".to_string(),
                hint: "/resume".to_string(),
                group: false,
            },
        ];
        if self.is_busy() {
            items.push(PickItem {
                label: format!("● Current session ({})", short_id(&self.session_id)),
                value: "cur".to_string(),
                hint: "working · Ctrl+X stops".to_string(),
                group: false,
            });
        }
        if !self.dash_sessions.is_empty() {
            items.push(PickItem {
                label: format!("Saved sessions ({})", self.dash_sessions.len()),
                value: "group:saved".to_string(),
                hint: String::new(),
                group: true,
            });
            for s in &self.dash_sessions {
                items.push(PickItem {
                    label: format!("◇ {}", s.title.chars().take(30).collect::<String>()),
                    value: format!("ses:{}", s.id),
                    hint: format!("{} · {}", s.cwd, s.age),
                    group: false,
                });
            }
        }
        self.open_picker(
            "Dashboard (Ctrl+\\)",
            None,
            items,
            0,
            PickerAction::PickDashboard,
            false,
            true,
        );
    }

    pub fn run_slash(&mut self, line: &str) {
        let Some(parsed) = parse_slash_line(line) else {
            return;
        };
        let cmd = parsed.canonical.as_str();
        let arg = parsed.arg;

        match cmd {
            "/help" => self.open_text_modal("Help · Commands & Shortcuts", format_help_lines()),
            "/shortcuts" => {
                let mut lines = Vec::new();
                let mut grp = "";
                for b in crate::tui::keymap::KEYMAP {
                    if b.group != grp {
                        if !grp.is_empty() {
                            lines.push(Line::default());
                        }
                        grp = b.group;
                        lines.push(Line::from(Span::styled(grp, bold(TEAL))));
                    }
                    lines.push(Line::from(vec![
                        Span::styled(format!("  {:<22}", b.keys), fg(CYAN)),
                        Span::styled(b.action, fg(FG_DARK)),
                    ]));
                }
                self.open_text_modal("Shortcuts", lines);
            }
            "/plan" => {
                if self.opts.no_plan {
                    self.notice("plan mode is disabled (--no-plan or plan_mode = false)", NoticeLevel::Warn);
                    return;
                }
                if self.cfg.mode != "plan" {
                    self.request_mode_switch("plan", None);
                } else if arg.is_empty() {
                    self.notice("already in plan mode (read-only) · Shift+Tab or /ask to leave", NoticeLevel::Info);
                }
                if !arg.is_empty() {
                    self.start_turn(arg, Vec::new());
                }
            }
            "/ask" => {
                if self.cfg.mode == "ask" {
                    self.notice("already in ask mode", NoticeLevel::Info);
                } else {
                    self.request_mode_switch("ask", None);
                }
            }
            "/dont-ask" => {
                if self.cfg.mode == "dont-ask" {
                    self.notice("already in dont-ask mode · /ask to leave", NoticeLevel::Info);
                } else {
                    self.request_mode_switch("dont-ask", None);
                }
            }
            "/auto" => {
                let next = if self.cfg.mode == "auto" { "ask" } else { "auto" };
                self.request_mode_switch(next, None);
            }
            "/always-approve" => {
                let next = if self.cfg.mode == "always-approve" {
                    "ask"
                } else {
                    "always-approve"
                };
                self.request_mode_switch(next, Some("ask"));
            }
            "/mode" => {
                if arg.is_empty() {
                    self.open_mode_picker();
                } else if let Some(m) = resolve_mode_id(&arg) {
                    if m == "plan" && self.opts.no_plan {
                        self.notice("plan mode is disabled (--no-plan)", NoticeLevel::Warn);
                    } else {
                        self.request_mode_switch(m, None);
                    }
                } else {
                    self.notice(
                        format!("unknown mode {arg} (ask | plan | auto | dont-ask | always-approve)"),
                        NoticeLevel::Warn,
                    );
                }
            }
            "/model" => {
                let (a, session_only) = strip_flag(&arg, "--session");
                if a.is_empty() {
                    self.open_model_picker(&self.cfg.provider.clone(), session_only);
                } else {
                    let t = split_target(&a, &self.cfg);
                    self.switch_model(&t.provider, &t.model, session_only);
                }
            }
            "/provider" => self.open_provider_picker(),
            "/effort" => {
                let (a, session_only) = strip_flag(&arg, "--session");
                if a.is_empty() {
                    self.open_effort_picker(session_only);
                } else {
                    self.switch_effort(&a, session_only);
                }
            }
            "/variant" => {
                let (a, project) = strip_flag(&arg, "--project");
                if a.is_empty() {
                    let mut items = vec![PickItem {
                        label: "off".to_string(),
                        value: "off".to_string(),
                        hint: "OpenRouter default routing".to_string(),
                        group: false,
                    }];
                    for v in ROUTING_VARIANTS {
                        items.push(PickItem {
                            label: format!(":{v}"),
                            value: (*v).to_string(),
                            hint: match *v {
                                "nitro" => "highest throughput",
                                "floor" => "lowest price",
                                _ => "best tool-calling quality",
                            }
                            .to_string(),
                            group: false,
                        });
                    }
                    let idx = items
                        .iter()
                        .position(|i| i.value == self.cfg.model_variant)
                        .unwrap_or(0);
                    self.open_picker(
                        format!("OpenRouter variant (now {})", if self.cfg.model_variant.is_empty() { "off" } else { &self.cfg.model_variant }),
                        None,
                        items,
                        idx,
                        PickerAction::PickVariant { project },
                        false,
                        false,
                    );
                } else {
                    self.apply_config_setting("model_variant", &a, project, false);
                }
            }
            "/fallback" => {
                let (a, project) = strip_flag(&arg, "--project");
                if a == "default" {
                    self.unset_config_setting("fallback_models", project);
                } else if !a.is_empty() {
                    self.apply_config_setting("fallback_models", &a, project, false);
                } else {
                    let cur = self
                        .cfg
                        .fallback_models
                        .as_ref()
                        .map(|v| v.join(", "))
                        .unwrap_or_default();
                    self.open_input(
                        "Fallback models (comma-separated, none, or default)",
                        Vec::new(),
                        "provider:model list · empty or default restores free chain",
                        cur,
                        false,
                        InputAction::Fallback { project },
                    );
                }
            }
            "/subagents" | "/subagent-effort" => {
                let is_model = cmd == "/subagents";
                let key = if is_model { "subagent_model" } else { "subagent_effort" };
                let (a0, project) = strip_flag(&arg, "--project");
                let (a, session_only) = strip_flag(&a0, "--session");
                if project && session_only {
                    self.notice("use either --project or --session", NoticeLevel::Warn);
                    return;
                }
                if !a.is_empty() {
                    self.apply_config_setting(key, &a, project, session_only);
                    return;
                }
                let lines = match subagent_plan(&self.cfg) {
                    Ok(plan) => describe_plan(&plan)
                        .into_iter()
                        .map(|l| Line::from(Span::styled(l, fg(FG))))
                        .collect(),
                    Err(e) => vec![Line::from(Span::styled(e, fg(RED)))],
                };
                self.open_text_modal(
                    if is_model { "Subagent models" } else { "Subagent effort" },
                    lines,
                );
            }
            "/max-agents" => {
                let (a0, project) = strip_flag(&arg, "--project");
                let (a, session_only) = strip_flag(&a0, "--session");
                if project && session_only {
                    self.notice("use either --project or --session", NoticeLevel::Warn);
                    return;
                }
                if !a.is_empty() {
                    let v = if matches!(a.to_ascii_lowercase().as_str(), "off" | "default" | "none") {
                        "0"
                    } else {
                        a.as_str()
                    };
                    self.apply_config_setting("max_agents", v, project, session_only);
                } else {
                    let lines = vec![
                        Line::from(Span::styled(
                            format!("max_agents: {} (0 = off, 1 = solo)", self.cfg.max_agents),
                            fg(FG),
                        )),
                        Line::from(Span::styled(
                            format!("max_subagents: {}", self.cfg.max_subagents),
                            fg(FG),
                        )),
                        Line::default(),
                        Line::from(Span::styled("/max-agents <n|off> [--project|--session]", fg(TEAL))),
                    ];
                    self.open_text_modal("Max agents", lines);
                }
            }
            "/resume" => {
                if self.is_busy() {
                    self.notice("wait for turn to finish or stop with Ctrl+C", NoticeLevel::Warn);
                    return;
                }
                if !arg.is_empty() {
                    if let Some(m) = find_session(&arg, None) {
                        self.restart_fresh(Some(&m.id));
                    } else {
                        self.notice(format!("no session matches \"{arg}\""), NoticeLevel::Warn);
                    }
                    return;
                }
                let list = list_sessions(Some(&self.cwd), false, 30);
                let items: Vec<PickItem> = list
                    .into_iter()
                    .filter(|s| s.id != self.session_id)
                    .map(|s| PickItem {
                        label: s.title.chars().take(34).collect(),
                        value: s.id.clone(),
                        hint: format!("{}t · {}", s.turns, short_id(&s.id)),
                        group: false,
                    })
                    .collect();
                if items.is_empty() {
                    self.notice("no other saved sessions in this folder", NoticeLevel::Info);
                    return;
                }
                self.open_picker(
                    format!("Resume · {}", tildify(&self.cwd)),
                    None,
                    items,
                    0,
                    PickerAction::PickResume,
                    false,
                    false,
                );
            }
            "/new" => self.restart_fresh(None),
            "/rewind" => {
                self.notice("the saved log stays", NoticeLevel::Info);
                self.restart_fresh(None);
            }
            "/compact" => {
                if self.is_busy() {
                    self.notice("wait for the running turn to finish before compacting", NoticeLevel::Warn);
                    return;
                }
                let Some(ref mut sess) = self.session else { return };
                let res = tokio::task::block_in_place(|| {
                    tokio::runtime::Handle::current().block_on(sess.compact())
                });
                match res {
                    Ok((before, after)) => {
                        self.notice(
                            format!("compacted context: {before} -> {after} estimated tokens"),
                            NoticeLevel::Info,
                        );
                    }
                    Err(e) => self.notice(format!("compact failed: {e}"), NoticeLevel::Warn),
                }
            }
            "/context" => {
                let mode = get_mode(&self.cfg.mode);
                let preset = preset_for(mode, &self.cfg.sandbox);
                let cw = context_window_for(&self.cfg.provider, &self.cfg.model, &self.cfg);
                let used = self
                    .stats
                    .prompt_tokens
                    .unwrap_or(0)
                    .saturating_add(self.stats.completion_tokens.unwrap_or(0));
                let pct = if cw > 0 { (used * 100) / cw as u64 } else { 0 };
                let home = dirs::home_dir();
                let hidden_n = hidden_paths(home.as_deref(), Some(&paths().home), Some(&self.cwd)).len();
                let lines = vec![
                    kv_line("context", &format!("{used} / {cw} tokens ({pct}%)")),
                    kv_line("model", &format!("{}:{}", self.cfg.provider, self.cfg.model)),
                    kv_line("effort", if self.cfg.effort.is_empty() { "default" } else { &self.cfg.effort }),
                    kv_line("transport", &self.transport_label),
                    kv_line("mode", &format!("{} ({})", mode.id, preset.as_str())),
                    kv_line("network", if self.cfg.tool_network { "allowed for shell" } else { "blocked unless approved" }),
                    kv_line("hidden", &format!("{hidden_n} sensitive paths protected")),
                ];
                self.open_text_modal("Context", lines);
            }
            "/copy" => {
                let mut parts = arg.split_whitespace();
                let n = parts
                    .next()
                    .and_then(|s| s.parse::<usize>().ok())
                    .unwrap_or(1)
                    .max(1);
                let file_arg = if arg.split_whitespace().next().is_some_and(|s| s.parse::<usize>().is_ok()) {
                    parts.next()
                } else {
                    arg.split_whitespace().next()
                };
                let answers: Vec<String> = self
                    .entries
                    .iter()
                    .rev()
                    .filter_map(|e| match e {
                        Entry::Assistant { text, .. } if !text.trim().is_empty() => Some(text.clone()),
                        _ => None,
                    })
                    .collect();
                let Some(target) = answers.get(n - 1) else {
                    self.notice("no assistant response to copy yet", NoticeLevel::Warn);
                    return;
                };
                if let Some(f) = file_arg {
                    let p = self.cwd.join(f);
                    match fs::write(&p, target) {
                        Ok(()) => self.notice(format!("wrote {} bytes to {}", target.len(), tildify(&p)), NoticeLevel::Info),
                        Err(e) => self.notice(format!("write failed: {e}"), NoticeLevel::Error),
                    }
                } else {
                    match copy_to_clipboard(target) {
                        Ok(via) => self.notice(format!("copied {} chars via {via}", target.len()), NoticeLevel::Info),
                        Err(e) => self.notice(e, NoticeLevel::Warn),
                    }
                }
            }
            "/export" => {
                let out_path = if arg.is_empty() {
                    self.cwd.join(format!("{COMMAND}-session-{}.md", short_id(&self.session_id)))
                } else {
                    self.cwd.join(&arg)
                };
                let content = export_session(&self.session_id, false).unwrap_or_else(|_| {
                    self.entries
                        .iter()
                        .map(|e| format!("## {}\n\n{}", e.kind_name(), e.plain_text()))
                        .collect::<Vec<_>>()
                        .join("\n\n")
                });
                match fs::write(&out_path, content) {
                    Ok(()) => self.notice(format!("exported to {}", tildify(&out_path)), NoticeLevel::Info),
                    Err(e) => self.notice(format!("export failed: {e}"), NoticeLevel::Error),
                }
            }
            "/history" => {
                let lines = if self.history.is_empty() {
                    vec![Line::from(Span::styled("no prompts yet", fg(COMMENT)))]
                } else {
                    self.history
                        .iter()
                        .enumerate()
                        .map(|(i, h)| {
                            Line::from(vec![
                                Span::styled(format!("{:>3}  ", i + 1), fg(DARK5)),
                                Span::styled(h.replace('\n', " ⏎ "), fg(FG)),
                            ])
                        })
                        .collect()
                };
                self.open_text_modal("Prompt history", lines);
            }
            "/recap" => {
                let prompt = "Give a short recap of this session so far: goal, what was done, what is still open, and the next step. Do not run tools.";
                self.start_turn(prompt.to_string(), Vec::new());
            }
            "/rename" => {
                let sid = self.session_id.clone();
                if arg.is_empty() {
                    self.open_input(
                        "Rename session",
                        Vec::new(),
                        "Enter saves · Esc cancels",
                        "",
                        false,
                        InputAction::RenameSession { session_id: sid },
                    );
                } else {
                    match rename_session(&sid, &arg) {
                        Ok(()) => self.notice(format!("session renamed: {arg}"), NoticeLevel::Info),
                        Err(e) => self.notice(format!("rename failed: {e}"), NoticeLevel::Warn),
                    }
                }
            }
            "/delete" => {
                let sid = self.session_id.clone();
                self.open_picker(
                    format!("Delete session {}? This cannot be undone.", short_id(&sid)),
                    None,
                    vec![
                        PickItem { label: "Keep it".into(), value: "no".into(), hint: String::new(), group: false },
                        PickItem { label: "Delete it and start fresh".into(), value: "yes".into(), hint: String::new(), group: false },
                    ],
                    0,
                    PickerAction::PickDelete { session_id: sid },
                    true,
                    false,
                );
            }
            "/session-info" => {
                let mode = get_mode(&self.cfg.mode);
                let lines = vec![
                    kv_line("id", &self.session_id),
                    kv_line("folder", &tildify(&self.cwd)),
                    kv_line("file", &tildify(&self.session_file)),
                    kv_line("model", &format!("{}:{}", self.cfg.provider, self.cfg.model)),
                    kv_line("transport", &self.transport_label),
                    kv_line("mode", mode.id),
                    kv_line("turns", &self.turns.to_string()),
                    kv_line(
                        "tokens",
                        &format!("{} in · {} out", self.total_prompt_tokens, self.total_completion_tokens),
                    ),
                    Line::default(),
                    Line::from(Span::styled(
                        format!("resume later: {COMMAND} --resume {}", self.session_id),
                        fg(COMMENT),
                    )),
                ];
                self.open_text_modal("Session info", lines);
            }
            "/usage" => {
                let mut lines = Vec::new();
                if let Ok(v) = usage_summary(Some(&self.session_id), None) {
                    if let Some(arr) = v.get("turns").and_then(|x| x.as_array()) {
                        lines.push(Line::from(Span::styled("turn  input      output     total      models", bold(TEAL))));
                        for row in arr {
                            let t = row.get("turn").and_then(|x| x.as_u64()).unwrap_or(0);
                            let inp = row.get("input").and_then(|x| x.as_u64()).unwrap_or(0);
                            let outp = row.get("output").and_then(|x| x.as_u64()).unwrap_or(0);
                            let tot = row.get("total").and_then(|x| x.as_u64()).unwrap_or(0);
                            lines.push(Line::from(Span::styled(
                                format!("{t:>4}  {inp:<10} {outp:<10} {tot:<10}"),
                                fg(FG),
                            )));
                        }
                    }
                }
                lines.push(Line::default());
                lines.push(Line::from(Span::styled(
                    format!(
                        "session totals: {} prompt · {} completion · {} total",
                        self.total_prompt_tokens,
                        self.total_completion_tokens,
                        self.total_prompt_tokens + self.total_completion_tokens
                    ),
                    bold(FG),
                )));
                self.open_text_modal("Usage", lines);
            }
            "/view-plan" => {
                let plan = self.entries.iter().rev().find_map(|e| match e {
                    Entry::Plan { items } => Some(items.clone()),
                    _ => None,
                });
                let Some(items) = plan else {
                    self.notice("no plan in this session yet", NoticeLevel::Warn);
                    return;
                };
                let lines = items
                    .into_iter()
                    .map(|it| {
                        let (g, c) = match it.status.as_str() {
                            "completed" => ("  ✔ ", GREEN),
                            "in_progress" => ("  ▸ ", YELLOW),
                            _ => ("  ○ ", DARK5),
                        };
                        Line::from(vec![
                            Span::styled(g, fg(c)),
                            Span::styled(it.content, fg(FG)),
                        ])
                    })
                    .collect();
                self.open_text_modal("Plan", lines);
            }
            "/settings" => self.open_settings_modal(),
            "/login" => {
                let p = self.cfg.provider.clone();
                self.open_input(
                    format!("{p} API key"),
                    vec![
                        format!("Saved to {} (mode 0600).", tildify(&paths().keys)),
                        "Sent only to the selected provider endpoint.".to_string(),
                    ],
                    "paste API key and press Enter · Esc cancels",
                    "",
                    true,
                    InputAction::LoginKey { provider: p },
                );
            }
            "/logout" => {
                let p = self.cfg.provider.clone();
                self.open_picker(
                    format!("Remove stored API key for {p}?"),
                    None,
                    vec![
                        PickItem { label: "Keep key".into(), value: "no".into(), hint: String::new(), group: false },
                        PickItem { label: "Remove key".into(), value: "yes".into(), hint: String::new(), group: false },
                    ],
                    0,
                    PickerAction::PickLogout { provider: p },
                    false,
                    false,
                );
            }
            "/mcps" => {
                let lines = if self.cfg.mcp_servers.is_empty() {
                    vec![Line::from(Span::styled(
                        format!("no MCP servers configured · add with `{COMMAND} mcp add <name> <cmd|url>`"),
                        fg(COMMENT),
                    ))]
                } else {
                    self.cfg
                        .mcp_servers
                        .iter()
                        .map(|(n, m)| {
                            let on = m.enabled != Some(false);
                            let target = m
                                .url
                                .clone()
                                .unwrap_or_else(|| m.command.clone().unwrap_or_default());
                            Line::from(vec![
                                Span::styled(
                                    format!("{} {:<18}", if on { "●" } else { "○" }, n),
                                    fg(if on { GREEN } else { DARK5 }),
                                ),
                                Span::styled(target, fg(FG_DARK)),
                            ])
                        })
                        .collect()
                };
                self.open_text_modal("MCP servers", lines);
            }
            "/peers" => {
                let Some(peers) = self.cfg.peers.clone() else {
                    self.notice(
                        format!("no peers configured · add one: `{COMMAND} peers add <name> --ssh <host>`"),
                        NoticeLevel::Info,
                    );
                    return;
                };
                if peers.is_empty() {
                    self.notice("no peers configured", NoticeLevel::Info);
                    return;
                }
                let filter = arg.trim().to_string();
                let targets: Vec<(String, crate::config::PeerConfig)> = if !filter.is_empty()
                    && filter != "status"
                    && filter != "list"
                {
                    if let Some(p) = peers.get(&filter) {
                        vec![(filter, p.clone())]
                    } else {
                        self.notice(format!("no peer \"{filter}\""), NoticeLevel::Warn);
                        return;
                    }
                } else {
                    peers.into_iter().collect()
                };
                self.notice(format!("probing {} peer(s)...", targets.len()), NoticeLevel::Info);
                let tx = self.bg_tx.clone();
                tokio::spawn(async move {
                    let mut lines = Vec::new();
                    for (name, p) in targets {
                        let pr = probe_peer(Some(&name), &p).await;
                        if pr.reachable {
                            lines.push(Line::from(vec![
                                Span::styled("● ", fg(GREEN)),
                                Span::styled(format!("{name:<14}"), bold(CYAN)),
                                Span::styled(
                                    format!("{} ({}ms · {} · {})", pr.target, pr.latency_ms, pr.transport, pr.bscode_version),
                                    fg(FG),
                                ),
                            ]));
                        } else {
                            lines.push(Line::from(vec![
                                Span::styled("○ ", fg(RED)),
                                Span::styled(format!("{name:<14}"), bold(CYAN)),
                                Span::styled(
                                    format!("unreachable ({})", pr.error.unwrap_or_else(|| "offline".into())),
                                    fg(RED),
                                ),
                            ]));
                        }
                    }
                    let _ = tx.send(BgResult::ModalLines {
                        title: "Peers".to_string(),
                        lines,
                    });
                });
            }
            "/sync" => {
                let Some(peers) = self.cfg.peers.clone() else {
                    self.notice("no peers configured", NoticeLevel::Warn);
                    return;
                };
                let mut peer_name = String::new();
                let mut pull = false;
                let mut push = false;
                let mut cwd_only = false;
                let mut dry_run = false;
                let mut all = false;
                for tok in arg.split_whitespace() {
                    match tok {
                        "--pull" => pull = true,
                        "--push" => push = true,
                        "--cwd" => cwd_only = true,
                        "--dry-run" => dry_run = true,
                        "--all" => all = true,
                        t if t.starts_with('-') => {
                            self.notice(format!("unknown /sync flag {t}"), NoticeLevel::Warn);
                            return;
                        }
                        t if peer_name.is_empty() => peer_name = t.to_string(),
                        t => {
                            self.notice(format!("unexpected arg {t}"), NoticeLevel::Warn);
                            return;
                        }
                    }
                }
                if pull && push {
                    self.notice("use either --pull or --push, not both", NoticeLevel::Warn);
                    return;
                }
                let targets: Vec<(String, crate::config::PeerConfig)> = if !peer_name.is_empty() {
                    let Some(p) = peers.get(&peer_name) else {
                        self.notice(format!("no peer \"{peer_name}\""), NoticeLevel::Warn);
                        return;
                    };
                    vec![(peer_name, p.clone())]
                } else {
                    peers.into_iter().collect()
                };
                let direction = if pull { "pull" } else if push { "push" } else { "both" };
                let cwd_opt = if cwd_only { Some(self.cwd.clone()) } else { None };
                self.notice("syncing peers...", NoticeLevel::Info);
                let tx = self.bg_tx.clone();
                tokio::spawn(async move {
                    let mut parts = Vec::new();
                    let mut errs = Vec::new();
                    for (name, peer) in targets {
                        let opts = SyncOptions {
                            direction,
                            cwd: cwd_opt.as_deref(),
                            all,
                            dry_run,
                            ..Default::default()
                        };
                        match sync_sessions_with_peer(&name, &peer, opts).await {
                            Ok(r) => parts.push(format!(
                                "{}: pulled {}, pushed {}, skipped {}",
                                r.peer, r.pulled, r.pushed, r.skipped
                            )),
                            Err(e) => errs.push(format!("{name}: {e}")),
                        }
                    }
                    if !parts.is_empty() {
                        let _ = tx.send(BgResult::Notice {
                            text: format!("sync {}", parts.join(" · ")),
                            level: NoticeLevel::Info,
                        });
                    }
                    if !errs.is_empty() {
                        let _ = tx.send(BgResult::Notice {
                            text: format!("sync error: {}", errs.join("; ")),
                            level: NoticeLevel::Warn,
                        });
                    }
                });
            }
            "/doctor" => {
                let mode = get_mode(&self.cfg.mode);
                let preset = preset_for(mode, &self.cfg.sandbox);
                let has_key = get_key(&self.cfg.provider, &self.cfg).is_some();
                let lines = vec![
                    doc_row(self.session.is_some() || self.is_busy(), "agent session active"),
                    doc_row(
                        preset != crate::config::SandboxPreset::DangerFullAccess,
                        &format!("sandbox {}", preset.as_str()),
                    ),
                    doc_row(!self.cfg.tool_network, if self.cfg.tool_network { "tool network ALLOWED" } else { "tool network blocked" }),
                    doc_row(has_key, &format!("{} API key {}", self.cfg.provider, if has_key { "configured" } else { "missing" })),
                    Line::default(),
                    Line::from(Span::styled(format!("full diagnostics: {COMMAND} doctor"), fg(COMMENT))),
                ];
                self.open_text_modal("Doctor", lines);
            }
            "/release-notes" => {
                let lines: Vec<Line<'static>> = CHANGELOG_MD
                    .lines()
                    .take(200)
                    .map(|l| Line::from(Span::styled(l.to_string(), fg(if l.starts_with('#') { TEAL } else { FG_DARK }))))
                    .collect();
                self.open_text_modal(format!("Release notes · v{VERSION}"), lines);
            }
            "/image" => {
                let a = arg.trim();
                if a == "clear" {
                    self.pending_images.clear();
                    self.notice("image attachments cleared", NoticeLevel::Info);
                } else if a.is_empty() || a == "paste" || a == "clipboard" {
                    self.notice("pass an image path: /image <path> or @file.png", NoticeLevel::Info);
                } else {
                    match load_image_attachment(Path::new(a), &self.cwd) {
                        Ok(att) => {
                            self.notice(format!("attached {} ({} bytes)", a, att.bytes), NoticeLevel::Info);
                            self.pending_images.push(att);
                        }
                        Err(e) => self.notice(e, NoticeLevel::Warn),
                    }
                }
            }
            "/skills" => {
                let skills = list_skills(&self.cwd, self.cfg.agents_skills);
                let mut lines = vec![Line::from(Span::styled(
                    format!("{} skills loaded:", skills.len()),
                    fg(COMMENT),
                ))];
                for s in skills {
                    lines.push(Line::from(vec![
                        Span::styled(s.name, bold(YELLOW)),
                        Span::styled(format!("  ({})", s.source), fg(DARK3)),
                    ]));
                    if !s.description.is_empty() {
                        lines.push(Line::from(Span::styled(format!("  {}", s.description), fg(FG_DARK))));
                    }
                }
                self.open_text_modal("Skills", lines);
            }
            "/transcript" => {
                let md = export_session(&self.session_id, false).unwrap_or_else(|_| {
                    self.entries
                        .iter()
                        .map(|e| format!("[{}] {}", e.kind_name(), e.plain_text()))
                        .collect::<Vec<_>>()
                        .join("\n\n")
                });
                let lines = md
                    .lines()
                    .map(|l| Line::from(Span::styled(cell_safe(l), fg(FG))))
                    .collect();
                self.open_text_modal("Transcript", lines);
            }
            "/find" => {
                let q = arg.trim().to_ascii_lowercase();
                if q.is_empty() {
                    self.notice("usage: /find <text>", NoticeLevel::Warn);
                    return;
                }
                let mut hits = Vec::new();
                for (i, e) in self.entries.iter().enumerate() {
                    for l in e.plain_text().lines() {
                        if l.to_ascii_lowercase().contains(&q) {
                            hits.push(Line::from(vec![
                                Span::styled(format!("#{:<3} {:<10}", i + 1, e.kind_name()), fg(DARK5)),
                                Span::styled(cell_safe(l.trim()), fg(FG)),
                            ]));
                        }
                    }
                }
                if hits.is_empty() {
                    hits.push(Line::from(Span::styled("no matches", fg(COMMENT))));
                }
                self.open_text_modal(format!("Find \"{}\" ({} hits)", arg.trim(), hits.len()), hits);
            }
            "/queue" => {
                let lines = if self.queue.is_empty() {
                    vec![Line::from(Span::styled("nothing queued", fg(COMMENT)))]
                } else {
                    self.queue
                        .iter()
                        .enumerate()
                        .map(|(i, q)| {
                            Line::from(vec![
                                Span::styled(format!("{:>3}  ", i + 1), fg(DARK5)),
                                Span::styled(q.text.replace('\n', " ⏎ "), fg(FG)),
                            ])
                        })
                        .collect()
                };
                self.open_text_modal("Queued prompts", lines);
            }
            "/privacy" => {
                let base = if self.cfg.provider == "openrouter" {
                    "https://openrouter.ai/api/v1".to_string()
                } else {
                    self.cfg
                        .providers
                        .get(&self.cfg.provider)
                        .map(|p| p.base_url.clone())
                        .unwrap_or_else(|| "?".into())
                };
                let lines = vec![
                    kv_line("model calls", &format!("sent only to {} ({base})", self.cfg.provider)),
                    kv_line("telemetry", "none: zero analytics or remote logging"),
                    kv_line("shell tools", if self.cfg.tool_network { "network allowed" } else { "sandboxed, offline unless approved" }),
                    kv_line("keys", &format!("stored in {} (0600)", tildify(&paths().keys))),
                    kv_line("sessions", &format!("stored locally under {}", tildify(&paths().home))),
                ];
                self.open_text_modal("Privacy", lines);
            }
            "/docs" => {
                let key = arg.trim().to_ascii_lowercase();
                if key.is_empty() {
                    let lines = vec![
                        Line::from(Span::styled("/docs readme", fg(CYAN))),
                        Line::from(Span::styled("/docs commands", fg(CYAN))),
                        Line::from(Span::styled("/docs security", fg(CYAN))),
                        Line::from(Span::styled("/docs changelog", fg(CYAN))),
                        Line::from(Span::styled("/docs credits", fg(CYAN))),
                    ];
                    self.open_text_modal("Bundled docs", lines);
                } else {
                    let doc = match key.trim_end_matches(".md") {
                        "readme" => Some(("README.md", README_MD)),
                        "commands" => Some(("COMMANDS.md", COMMANDS_MD)),
                        "security" => Some(("SECURITY.md", SECURITY_MD)),
                        "changelog" => Some(("CHANGELOG.md", CHANGELOG_MD)),
                        "credits" => Some(("CREDITS.md", CREDITS_MD)),
                        _ => None,
                    };
                    if let Some((title, body)) = doc {
                        let lines = body
                            .lines()
                            .map(|l| Line::from(Span::styled(l.to_string(), fg(FG))))
                            .collect();
                        self.open_text_modal(title, lines);
                    } else {
                        self.notice(format!("unknown doc {key} (try readme, commands, security, changelog, credits)"), NoticeLevel::Warn);
                    }
                }
            }
            "/tutorial" => {
                let tips = [
                    "Shift+Tab cycles permission modes: ask -> plan -> auto -> always-approve.",
                    "Type ! on an empty prompt to run a local shell command (!git status).",
                    "Ctrl+O expands or collapses thinking and tool output blocks.",
                    "Prompts submitted while the agent works are queued (/queue).",
                    "Attach images with @file.png or /image <path>.",
                    "/compact frees context; /context shows current usage.",
                ];
                let lines = tips
                    .iter()
                    .map(|t| Line::from(vec![Span::styled(" • ", fg(TEAL)), Span::styled(*t, fg(FG))]))
                    .collect();
                self.open_text_modal("Quick tips", lines);
            }
            "/dashboard" => self.open_dashboard(),
            "/fullscreen" => {
                self.screen_minimal = false;
                self.notice("dashboard layout -> fullscreen", NoticeLevel::Info);
            }
            "/minimal" => {
                self.screen_minimal = true;
                self.notice("dashboard layout -> minimal", NoticeLevel::Info);
            }
            "/mouse" => {
                if !self.opts.fullscreen {
                    self.notice("mouse capture is off in inline mode", NoticeLevel::Warn);
                    return;
                }
                let next = match arg.trim() {
                    "on" => true,
                    "off" => false,
                    _ => !self.mouse_active,
                };
                self.mouse_active = next;
                self.notice(
                    if next {
                        "mouse capture on (wheel scrolls, click selects; Shift+drag selects text)"
                    } else {
                        "mouse capture off (terminal drag selects text)"
                    },
                    NoticeLevel::Info,
                );
            }
            "/thinking" => {
                self.expand_all = !self.expand_all;
                self.notice(
                    if self.expand_all { "thinking/tool blocks expanded" } else { "thinking/tool blocks collapsed" },
                    NoticeLevel::Info,
                );
            }
            "/about" => {
                let lines = CREDITS_MD
                    .lines()
                    .map(|l| Line::from(Span::styled(l.to_string(), fg(FG_DARK))))
                    .collect();
                self.open_text_modal(format!("About {NAME}"), lines);
            }
            "/update" => {
                let cfg_c = self.cfg.clone();
                let tx = self.bg_tx.clone();
                self.notice("checking for updates...", NoticeLevel::Info);
                tokio::spawn(async move {
                    let ch = crate::update::channel_of(&cfg_c);
                    let st = crate::update::check_status(&cfg_c, ch).await;
                    let text = if let Some(err) = st.error {
                        format!("update check failed: {err}")
                    } else if st.update_available {
                        format!(
                            "{NAME} {} available (current: {}) · run `{COMMAND} update`",
                            st.latest_version.unwrap_or_default(),
                            st.current_version
                        )
                    } else {
                        format!("{NAME} v{} is up to date", st.current_version)
                    };
                    let _ = tx.send(BgResult::Notice {
                        text,
                        level: NoticeLevel::Info,
                    });
                });
            }
            "/quit" => self.should_quit = true,
            other => {
                self.notice(
                    format!("unknown command {other}. /help lists commands"),
                    NoticeLevel::Warn,
                );
            }
        }
    }

    fn apply_config_setting(&mut self, key: &str, val: &str, project: bool, session_only: bool) {
        if project {
            let pf = self
                .cfg
                .project_file
                .clone()
                .unwrap_or_else(|| self.cwd.join(".bs").join("config.json"));
            let mut map: serde_json::Map<String, serde_json::Value> = fs::read_to_string(&pf)
                .ok()
                .and_then(|s| serde_json::from_str(&s).ok())
                .unwrap_or_default();
            let mut tmp = self.cfg.clone();
            if let Err(e) = apply_setting(&mut tmp, key, val) {
                self.notice(e, NoticeLevel::Warn);
                return;
            }
            if let Ok(v) = crate::config::setting_value(&tmp, key) {
                let camel_key = match key {
                    "model_variant" => "modelVariant",
                    "fallback_models" => "fallbackModels",
                    "subagent_model" => "subagentModel",
                    "subagent_effort" => "subagentEffort",
                    "max_agents" => "maxAgents",
                    _ => key,
                };
                map.insert(camel_key.to_string(), v);
                if let Err(e) = crate::config::write_json_atomic(&pf, &serde_json::Value::Object(map), 0o600) {
                    self.notice(e, NoticeLevel::Error);
                    return;
                }
            }
            self.cfg = effective_config(&self.cwd);
            if let Some(ref mut sess) = self.session {
                sess.cfg = self.cfg.clone();
            }
            self.notice(format!("{key} -> {val} [project]"), NoticeLevel::Info);
            return;
        }
        if let Err(e) = apply_setting(&mut self.cfg, key, val) {
            self.notice(e, NoticeLevel::Warn);
            return;
        }
        if let Some(ref mut sess) = self.session {
            sess.cfg = self.cfg.clone();
        }
        if !session_only {
            let mut saved = load_config();
            let _ = apply_setting(&mut saved, key, val);
            let _ = save_config(&saved);
        }
        let scope = if session_only { " (this session)" } else { "" };
        self.notice(format!("{key} -> {val}{scope}"), NoticeLevel::Info);
    }

    fn unset_config_setting(&mut self, key: &str, project: bool) {
        if project {
            if let Some(pf) = &self.cfg.project_file {
                if let Ok(mut map) = fs::read_to_string(pf)
                    .ok()
                    .and_then(|s| serde_json::from_str::<serde_json::Map<String, serde_json::Value>>(&s).ok())
                    .ok_or(())
                {
                    map.remove(key);
                    let _ = crate::config::write_json_atomic(pf, &serde_json::Value::Object(map), 0o600);
                }
            }
        }
        let _ = unset_setting(&mut self.cfg, key);
        if let Some(ref mut sess) = self.session {
            sess.cfg = self.cfg.clone();
        }
        if !project {
            let mut saved = load_config();
            let _ = unset_setting(&mut saved, key);
            let _ = save_config(&saved);
        }
        self.notice(format!("{key} reset to default"), NoticeLevel::Info);
    }

    fn submit_prompt(&mut self) {
        let raw = self.input.trim().to_string();
        if raw.is_empty() && self.pending_images.is_empty() {
            return;
        }
        if !raw.is_empty() {
            self.history.retain(|x| x != &raw);
            self.history.insert(0, raw.clone());
            if self.history.len() > 200 {
                self.history.truncate(200);
            }
        }
        self.hist_idx = -1;
        self.hist_draft.clear();
        self.input.clear();
        self.cursor = 0;
        self.dropdown_idx = 0;
        self.scroll_from_bottom = 0;

        if raw.starts_with('/') || raw == "-m" || raw.starts_with("-m ") {
            self.run_slash(&raw);
            return;
        }

        if let Some(cmd) = raw.strip_prefix('!') {
            let cmd = cmd.trim().to_string();
            if !cmd.is_empty() {
                self.run_shell_escape(cmd);
                return;
            }
        }

        let (cleaned_text, img_paths) = extract_image_refs(&raw, &self.cwd);
        let mut imgs = std::mem::take(&mut self.pending_images);
        for p in img_paths {
            match load_image_attachment(&p, &self.cwd) {
                Ok(att) => imgs.push(att),
                Err(e) => self.notice(e, NoticeLevel::Warn),
            }
        }
        let final_text = if cleaned_text.is_empty() && !imgs.is_empty() {
            "Describe this image.".to_string()
        } else {
            cleaned_text
        };
        if final_text.is_empty() {
            return;
        }
        self.start_turn(final_text, imgs);
    }

    fn run_shell_escape(&mut self, cmd: String) {
        let cwd = self.cwd.clone();
        let tx = self.bg_tx.clone();
        self.notice(format!("$ {cmd}"), NoticeLevel::Info);
        tokio::spawn(async move {
            let shell = std::env::var("SHELL").unwrap_or_else(|_| "/bin/sh".to_string());
            let res = tokio::process::Command::new(shell)
                .arg("-c")
                .arg(&cmd)
                .current_dir(&cwd)
                .output()
                .await;
            let (title, body) = match res {
                Ok(out) => {
                    let code = out.status.code().unwrap_or(1);
                    let mut combined = String::from_utf8_lossy(&out.stdout).to_string();
                    combined.push_str(&String::from_utf8_lossy(&out.stderr));
                    (format!("$ {cmd} · exit {code}"), combined)
                }
                Err(e) => (format!("$ {cmd} · error"), e.to_string()),
            };
            let lines = if body.trim().is_empty() {
                vec![Line::from(Span::styled("(no output)", fg(COMMENT)))]
            } else {
                body.lines()
                    .take(500)
                    .map(|l| Line::from(Span::styled(cell_safe(l), fg(FG))))
                    .collect()
            };
            let _ = tx.send(BgResult::ModalLines { title, lines });
        });
    }

    fn handle_picker_pick(&mut self, val: String, action: PickerAction) {
        self.modal = None;
        self.picker_action = None;
        match action {
            PickerAction::ModeSwitch { .. } => {
                if let Some(m) = val.strip_prefix("yes:") {
                    let left_plan = self.cfg.mode == "plan" && m != "plan";
                    self.apply_mode_immediate(m, left_plan);
                } else if let Some(sk) = val.strip_prefix("skip:") {
                    self.request_mode_switch(sk, None);
                } else {
                    self.notice(format!("stayed in {}", get_mode(&self.cfg.mode).label), NoticeLevel::Info);
                }
            }
            PickerAction::PickMode => {
                if val != self.cfg.mode {
                    self.request_mode_switch(&val, None);
                }
            }
            PickerAction::PickModel { provider, session_only } => {
                if val == "__other" {
                    self.open_input(
                        format!("Model id · {provider}"),
                        Vec::new(),
                        "e.g. vendor/model-name:free",
                        "",
                        false,
                        InputAction::CustomModel { provider, session_only },
                    );
                } else if let Some((p, m)) = val.split_once('\0') {
                    self.switch_model(p, m, session_only);
                }
            }
            PickerAction::PickProvider => {
                if val == "__add_url" {
                    self.open_input(
                        "Provider name",
                        Vec::new(),
                        "lowercase alphanumeric or dashes, e.g. myllm",
                        "",
                        false,
                        InputAction::CustomProviderName,
                    );
                } else if let Some(pn) = val.strip_prefix("__preset:") {
                    if let Some(pr) = PRESETS.iter().find(|p| p.name == pn) {
                        self.cfg.providers.insert(
                            pr.name.to_string(),
                            crate::config::ProviderConfig {
                                base_url: pr.base_url.to_string(),
                                preset: Some(pr.name.to_string()),
                                no_key: Some(pr.local),
                                api: Some(pr.api.to_string()),
                                ..Default::default()
                            },
                        );
                        self.persist_config();
                        self.cfg.provider = pr.name.to_string();
                        self.notice(format!("added provider {}", pr.name), NoticeLevel::Info);
                        self.open_model_picker(pr.name, false);
                    }
                } else {
                    self.cfg.provider = val.clone();
                    if let Some(first) = models_for(&val, &self.cfg).first() {
                        self.switch_model(&val, &first.id.clone(), false);
                    } else {
                        self.open_model_picker(&val, false);
                    }
                }
            }
            PickerAction::PickEffort { session_only } => {
                self.switch_effort(&val, session_only);
            }
            PickerAction::PickVariant { project } => {
                self.apply_config_setting("model_variant", &val, project, false);
            }
            PickerAction::PickResume => {
                self.restart_fresh(Some(&val));
            }
            PickerAction::PickDelete { session_id } => {
                if val == "yes" {
                    match delete_session(&session_id) {
                        Ok(()) => {
                            self.restart_fresh(None);
                            self.notice(format!("deleted session {session_id}"), NoticeLevel::Info);
                        }
                        Err(e) => self.notice(format!("delete failed: {e}"), NoticeLevel::Warn),
                    }
                }
            }
            PickerAction::PickLogout { provider } => {
                if val == "yes" {
                    match remove_key(&provider) {
                        Ok(true) => self.notice(format!("removed stored key for {provider}"), NoticeLevel::Info),
                        Ok(false) => self.notice(format!("no stored key for {provider}"), NoticeLevel::Info),
                        Err(e) => self.notice(e, NoticeLevel::Warn),
                    }
                }
            }
            PickerAction::PickSettings => match val.as_str() {
                "login" => self.run_slash("/login"),
                "provider" => self.open_provider_picker(),
                "model" => self.open_model_picker(&self.cfg.provider.clone(), false),
                "mode" => self.open_mode_picker(),
                "effort" => self.open_effort_picker(false),
                "variant" => self.run_slash("/variant"),
                "fallback" => self.run_slash("/fallback"),
                "network" => {
                    let next = !self.cfg.tool_network;
                    self.cfg.tool_network = next;
                    if let Some(ref mut sess) = self.session {
                        sess.set_tool_network(next);
                    }
                    self.notice(
                        if next { "tool network ALLOWED" } else { "tool network blocked" },
                        NoticeLevel::Info,
                    );
                }
                "thinking" => self.run_slash("/thinking"),
                _ => {}
            },
            PickerAction::PickDashboard => {
                if val == "new" {
                    self.restart_fresh(None);
                } else if val == "resume" {
                    self.run_slash("/resume");
                } else if let Some(sid) = val.strip_prefix("ses:") {
                    self.restart_fresh(Some(sid));
                }
            }
        }
    }

    fn handle_input_submit(&mut self, val: String, action: InputAction) {
        self.modal = None;
        self.input_action = None;
        match action {
            InputAction::RenameSession { session_id } => {
                if !val.is_empty() {
                    match rename_session(&session_id, &val) {
                        Ok(()) => self.notice(format!("renamed session: {val}"), NoticeLevel::Info),
                        Err(e) => self.notice(e, NoticeLevel::Warn),
                    }
                }
            }
            InputAction::Fallback { project } => {
                if val.is_empty() || val == "default" {
                    self.unset_config_setting("fallback_models", project);
                } else {
                    self.apply_config_setting("fallback_models", &val, project, false);
                }
            }
            InputAction::LoginKey { provider } => {
                if !val.is_empty() {
                    match save_key(&provider, &val) {
                        Ok(()) => self.notice(format!("saved {provider} API key (0600)"), NoticeLevel::Info),
                        Err(e) => self.notice(e, NoticeLevel::Error),
                    }
                }
            }
            InputAction::CustomModel { provider, session_only } => {
                if !val.is_empty() {
                    if provider == "openrouter" && !self.cfg.openrouter_models.contains(&val) {
                        self.cfg.openrouter_models.push(val.clone());
                    }
                    self.switch_model(&provider, &val, session_only);
                }
            }
            InputAction::CustomProviderName => {
                let name = val.to_ascii_lowercase();
                if name.is_empty() || name == "openrouter" || !name.chars().all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_') {
                    self.notice("invalid provider name", NoticeLevel::Warn);
                    return;
                }
                self.open_input(
                    format!("{name}: OpenAI-compatible base URL"),
                    Vec::new(),
                    "e.g. https://api.example.com/v1 or http://127.0.0.1:8000/v1",
                    "",
                    false,
                    InputAction::CustomProviderUrl { name },
                );
            }
            InputAction::CustomProviderUrl { name } => {
                if val.starts_with("http://") || val.starts_with("https://") {
                    self.cfg.providers.insert(
                        name.clone(),
                        crate::config::ProviderConfig {
                            base_url: val.trim_end_matches('/').to_string(),
                            api: Some("openai-completions".to_string()),
                            ..Default::default()
                        },
                    );
                    self.cfg.provider = name.clone();
                    self.persist_config();
                    self.notice(format!("added provider {name}"), NoticeLevel::Info);
                    self.open_model_picker(&name, false);
                } else {
                    self.notice("URL must start with http:// or https://", NoticeLevel::Warn);
                }
            }
        }
    }

    pub fn handle_key(&mut self, key: KeyEvent, term_cols: u16, term_rows: u16) {
        if key.kind == KeyEventKind::Release {
            return;
        }
        let ctrl = key.modifiers.contains(KeyModifiers::CONTROL);
        let alt = key.modifiers.contains(KeyModifiers::ALT);
        let shift = key.modifiers.contains(KeyModifiers::SHIFT);

        // 1. Modals get first priority
        if let Some(mut modal) = self.modal.take() {
            match &mut modal {
                ModalKind::Approval(st) => {
                    let now = Instant::now();
                    let armed = now >= st.armed_at;
                    let win_ms = self.cfg.approval_key_window_ms;
                    match key.code {
                        KeyCode::Esc => {
                            st.pending_hot = None;
                            if st.confirm_always.is_some() {
                                st.confirm_always = None;
                                st.note = Some("allow always cancelled".to_string());
                                self.modal = Some(modal);
                                return;
                            }
                            self.resolve_approval(ApprovalDecision::Deny);
                            return;
                        }
                        KeyCode::Up | KeyCode::Down | KeyCode::Left | KeyCode::Right => {
                            if let Some(ref mut conf) = st.confirm_always {
                                if now >= conf.armed_at {
                                    st.pending_hot = None;
                                    conf.yes_selected = !conf.yes_selected;
                                    st.note = None;
                                }
                            } else if armed {
                                st.pending_hot = None;
                                let cnt = st.option_count();
                                st.selected_idx = if key.code == KeyCode::Up || key.code == KeyCode::Left {
                                    (st.selected_idx + cnt - 1) % cnt
                                } else {
                                    (st.selected_idx + 1) % cnt
                                };
                                st.typed = false;
                            }
                            self.modal = Some(modal);
                            return;
                        }
                        KeyCode::Enter => {
                            match st.on_enter(self.input.is_empty(), now) {
                                ApprovalStep::Resolved(d) => {
                                    self.resolve_approval(d);
                                }
                                ApprovalStep::QueuePrompt => {
                                    let t = self.input.trim().to_string();
                                    self.input.clear();
                                    self.cursor = 0;
                                    if !t.is_empty() {
                                        self.queue.push(QueuedPrompt {
                                            text: t.clone(),
                                            images: Vec::new(),
                                        });
                                        st.note = Some(format!("queued \"{}\" (sends after turn)", t.chars().take(36).collect::<String>()));
                                    }
                                    self.modal = Some(modal);
                                }
                                _ => {
                                    self.modal = Some(modal);
                                }
                            }
                            return;
                        }
                        KeyCode::Backspace => {
                            if st.pending_hot.take().is_some() {
                                st.typed = true;
                                st.note = Some("answer cancelled".to_string());
                            } else if self.cursor > 0 {
                                let prev = prev_char_boundary(&self.input, self.cursor);
                                self.input.drain(prev..self.cursor);
                                self.cursor = prev;
                                st.typed = true;
                            }
                            self.modal = Some(modal);
                            return;
                        }
                        KeyCode::Char(c) if !ctrl && !alt => {
                            match st.on_char_key(c, self.input.is_empty(), win_ms, now) {
                                ApprovalStep::Resolved(d) => {
                                    self.resolve_approval(d);
                                }
                                ApprovalStep::TypeIntoPrompt(ch) => {
                                    self.input.insert(self.cursor, ch);
                                    self.cursor += ch.len_utf8();
                                    self.modal = Some(modal);
                                }
                                ApprovalStep::TypeStringIntoPrompt(c1, c2) => {
                                    self.input.insert(self.cursor, c1);
                                    self.cursor += c1.len_utf8();
                                    self.input.insert(self.cursor, c2);
                                    self.cursor += c2.len_utf8();
                                    self.modal = Some(modal);
                                }
                                _ => {
                                    self.modal = Some(modal);
                                }
                            }
                            return;
                        }
                        _ => {
                            self.modal = Some(modal);
                            return;
                        }
                    }
                }
                ModalKind::Picker {
                    items,
                    index,
                    dashboard,
                    ..
                } => {
                    if *dashboard && ctrl && key.code == KeyCode::Char('\\') {
                        self.picker_action = None;
                        return;
                    }
                    if key.code == KeyCode::Esc {
                        self.picker_action = None;
                        return;
                    }
                    if let Some(arm) = self.modal_armed_at {
                        if Instant::now() < arm {
                            self.modal = Some(modal);
                            return;
                        }
                    }
                    let step = |cur: usize, dir: isize, cnt: usize| -> usize {
                        if items.is_empty() {
                            return 0;
                        }
                        let mut i = cur;
                        let mut rem = cnt;
                        for _ in 0..(items.len() * cnt + 1) {
                            if rem == 0 {
                                break;
                            }
                            let next = (i as isize + dir).rem_euclid(items.len() as isize) as usize;
                            i = next;
                            if !items[i].group {
                                rem -= 1;
                            }
                        }
                        i
                    };
                    match key.code {
                        KeyCode::Up => *index = step(*index, -1, 1),
                        KeyCode::PageUp => *index = step(*index, -1, 8),
                        KeyCode::Down | KeyCode::Tab => *index = step(*index, 1, 1),
                        KeyCode::PageDown => *index = step(*index, 1, 8),
                        KeyCode::Enter => {
                            if let Some(it) = items.get(*index).cloned() {
                                if !it.group {
                                    if let Some(act) = self.picker_action.take() {
                                        self.handle_picker_pick(it.value, act);
                                        return;
                                    }
                                }
                            }
                        }
                        _ => {}
                    }
                    self.modal = Some(modal);
                    return;
                }
                ModalKind::Input { value, busy, .. } => {
                    if *busy {
                        self.modal = Some(modal);
                        return;
                    }
                    match key.code {
                        KeyCode::Esc => {
                            self.input_action = None;
                            return;
                        }
                        KeyCode::Enter => {
                            let val = value.trim().to_string();
                            if let Some(act) = self.input_action.take() {
                                self.handle_input_submit(val, act);
                                return;
                            }
                            return;
                        }
                        KeyCode::Backspace => {
                            value.pop();
                        }
                        KeyCode::Char('u') if ctrl => value.clear(),
                        KeyCode::Char(c) if !ctrl && !alt => value.push(c),
                        _ => {}
                    }
                    self.modal = Some(modal);
                    return;
                }
                ModalKind::Text { lines, offset, .. } => {
                    let max_off = lines.len().saturating_sub(5);
                    match key.code {
                        KeyCode::Esc | KeyCode::Enter | KeyCode::Char('q') => {
                            return;
                        }
                        KeyCode::Down => *offset = (*offset + 1).min(max_off),
                        KeyCode::PageDown => *offset = (*offset + 10).min(max_off),
                        KeyCode::Up => *offset = offset.saturating_sub(1),
                        KeyCode::PageUp => *offset = offset.saturating_sub(10),
                        _ => {}
                    }
                    self.modal = Some(modal);
                    return;
                }
            }
        }

        // 2. Global shortcuts
        if ctrl && key.code == KeyCode::Char('c') {
            if !self.input.is_empty() {
                self.input.clear();
                self.cursor = 0;
                self.hist_idx = -1;
                return;
            }
            if self.is_busy() {
                self.cancel_turn();
                return;
            }
            let now = Instant::now();
            if self.last_ctrl_c.is_some_and(|t| now.duration_since(t) < Duration::from_millis(1500)) {
                self.should_quit = true;
            } else {
                self.last_ctrl_c = Some(now);
                self.flash("press Ctrl+C again to exit");
            }
            return;
        }
        if ctrl && key.code == KeyCode::Char('d') && self.input.is_empty() {
            self.should_quit = true;
            return;
        }
        if ctrl && key.code == KeyCode::Char('q') {
            self.should_quit = true;
            return;
        }
        if ctrl && key.code == KeyCode::Char('x') {
            if self.is_busy() {
                self.cancel_turn();
            } else {
                self.run_slash("/shortcuts");
            }
            return;
        }
        if key.code == KeyCode::BackTab || (key.code == KeyCode::Tab && shift) {
            let (next, after) = cycle_mode(&self.cfg.mode, self.opts.no_plan);
            self.request_mode_switch(next.id, Some(after.id));
            return;
        }
        if ctrl && (key.code == KeyCode::Char('o') || key.code == KeyCode::Char('e')) {
            self.run_slash("/thinking");
            return;
        }
        if ctrl && key.code == KeyCode::Char('t') {
            self.run_slash("/view-plan");
            return;
        }
        if ctrl && key.code == KeyCode::Char('n') {
            self.run_slash("/new");
            return;
        }
        if ctrl && key.code == KeyCode::Char('r') {
            self.run_slash("/resume");
            return;
        }
        if ctrl && key.code == KeyCode::Char('p') {
            self.input = "/".to_string();
            self.cursor = 1;
            self.dropdown_idx = 0;
            self.focus = Focus::Prompt;
            return;
        }
        if ctrl && key.code == KeyCode::Char('\\') {
            self.open_dashboard();
            return;
        }
        if (ctrl && key.code == KeyCode::Char('.')) || key.code == KeyCode::F(1) {
            self.run_slash("/shortcuts");
            return;
        }
        if key.code == KeyCode::F(2) {
            self.open_settings_modal();
            return;
        }
        if ctrl && key.code == KeyCode::Char('s') {
            if !self.input.is_empty() {
                self.stash = Some(std::mem::take(&mut self.input));
                self.cursor = 0;
                self.hist_idx = -1;
                self.flash("draft stashed · Ctrl+S restores it");
            } else if let Some(st) = self.stash.take() {
                self.cursor = st.len();
                self.input = st;
                self.flash("draft restored");
            }
            return;
        }

        // Scroll chat with PageUp/PageDown anywhere
        let page = (term_rows as usize).saturating_sub(8).max(4);
        if key.code == KeyCode::PageUp {
            let max_sc = self.geom.total_lines.saturating_sub(self.geom.body_area.height as usize);
            self.scroll_from_bottom = (self.scroll_from_bottom + page).min(max_sc);
            return;
        }
        if key.code == KeyCode::PageDown {
            self.scroll_from_bottom = self.scroll_from_bottom.saturating_sub(page);
            return;
        }

        // Chat focus navigation
        if self.focus == Focus::Chat {
            match key.code {
                KeyCode::Tab | KeyCode::Esc | KeyCode::Char(' ') => {
                    self.focus = Focus::Prompt;
                    return;
                }
                KeyCode::Up | KeyCode::Char('k') => {
                    let cur = self
                        .selected_block
                        .as_deref()
                        .and_then(|id| self.geom.spans.iter().position(|s| s.id == id));
                    let next = match cur {
                        Some(0) | None => self.geom.spans.len().saturating_sub(1),
                        Some(i) => i - 1,
                    };
                    if let Some(sp) = self.geom.spans.get(next) {
                        self.selected_block = Some(sp.id.clone());
                    }
                    return;
                }
                KeyCode::Down | KeyCode::Char('j') => {
                    let cur = self
                        .selected_block
                        .as_deref()
                        .and_then(|id| self.geom.spans.iter().position(|s| s.id == id));
                    if let Some(i) = cur {
                        if i + 1 < self.geom.spans.len() {
                            self.selected_block = Some(self.geom.spans[i + 1].id.clone());
                        } else {
                            self.focus = Focus::Prompt;
                            self.scroll_from_bottom = 0;
                        }
                    }
                    return;
                }
                KeyCode::Enter | KeyCode::Left | KeyCode::Right | KeyCode::Char('h') | KeyCode::Char('l') => {
                    if let Some(ref id) = self.selected_block {
                        if key.code == KeyCode::Left || key.code == KeyCode::Char('h') {
                            self.expanded.remove(id);
                        } else if key.code == KeyCode::Right || key.code == KeyCode::Char('l') {
                            self.expanded.insert(id.clone());
                        } else if self.expanded.contains(id) {
                            self.expanded.remove(id);
                        } else {
                            self.expanded.insert(id.clone());
                        }
                    }
                    return;
                }
                _ => {
                    self.focus = Focus::Prompt;
                }
            }
        }

        // Dropdown handling
        let dropdown = build_dropdown_rows(&self.input, &self.cfg);
        if !dropdown.is_empty() {
            match key.code {
                KeyCode::Up => {
                    self.dropdown_idx = (self.dropdown_idx + dropdown.len() - 1) % dropdown.len();
                    return;
                }
                KeyCode::Down => {
                    self.dropdown_idx = (self.dropdown_idx + 1) % dropdown.len();
                    return;
                }
                KeyCode::Tab => {
                    if let Some(row) = dropdown.get(self.dropdown_idx % dropdown.len()) {
                        if self.input.starts_with("/model") || self.input.starts_with("/m") {
                            self.input = format!("/model {}:{}", row.left, row.right);
                        } else if self.input.starts_with("/effort") {
                            self.input = format!("/effort {}", row.left);
                        } else {
                            self.input = format!("{} ", row.left);
                        }
                        self.cursor = self.input.len();
                    }
                    return;
                }
                KeyCode::Enter => {
                    if !is_exact_command(&self.input) {
                        if let Some(row) = dropdown.get(self.dropdown_idx % dropdown.len()) {
                            if self.input.starts_with("/model") || self.input.starts_with("/m ") {
                                let p = row.left.clone();
                                let m = row.right.clone();
                                self.input.clear();
                                self.cursor = 0;
                                self.dropdown_idx = 0;
                                self.switch_model(&p, &m, false);
                                return;
                            } else if self.input.starts_with("/effort") {
                                let eff = row.left.clone();
                                self.input.clear();
                                self.cursor = 0;
                                self.dropdown_idx = 0;
                                self.switch_effort(&eff, false);
                                return;
                            } else if self.input.starts_with('/') {
                                let cmd = row.left.clone();
                                self.input.clear();
                                self.cursor = 0;
                                self.dropdown_idx = 0;
                                self.run_slash(&cmd);
                                return;
                            }
                        }
                    }
                }
                KeyCode::Esc => {
                    self.input.clear();
                    self.cursor = 0;
                    self.dropdown_idx = 0;
                    return;
                }
                _ => {}
            }
        }

        // Prompt Esc Esc clears
        if key.code == KeyCode::Esc {
            if !self.input.is_empty() {
                let now = Instant::now();
                if self.last_esc.is_some_and(|t| now.duration_since(t) < Duration::from_millis(ESC_ESC_MS)) {
                    self.stash = Some(std::mem::take(&mut self.input));
                    self.cursor = 0;
                    self.last_esc = None;
                    self.flash("prompt cleared · Ctrl+S restores it");
                } else {
                    self.last_esc = Some(now);
                    self.flash("Esc again to clear prompt");
                }
            } else if self.is_busy() {
                self.flash("Esc doesn't stop turn · Ctrl+C or Ctrl+X stops it");
            }
            return;
        }

        if key.code == KeyCode::Tab && !shift {
            if let Some(last) = self.geom.spans.last() {
                self.selected_block = Some(last.id.clone());
                self.focus = Focus::Chat;
            }
            return;
        }

        if key.code == KeyCode::Enter {
            if shift || alt || self.input.ends_with('\\') {
                if self.input.ends_with('\\') {
                    self.input.pop();
                    self.cursor = self.cursor.min(self.input.len());
                }
                self.input.insert(self.cursor, '\n');
                self.cursor += 1;
                return;
            }
            if self.input.trim().is_empty() && !self.queue.is_empty() && !self.is_busy() {
                let q = self.queue.remove(0);
                self.queue_idx = -1;
                self.start_turn(q.text, q.images);
                return;
            }
            self.submit_prompt();
            return;
        }

        // Prompt cursor & history
        let prompt_w = (term_cols as usize).saturating_sub(8).max(20);
        match key.code {
            KeyCode::Up => {
                if let Some(res) = history_key(
                    &self.input,
                    self.cursor,
                    self.hist_idx,
                    &self.hist_draft,
                    true,
                    &self.history,
                    prompt_w,
                ) {
                    self.input = res.input;
                    self.cursor = res.cursor;
                    self.hist_idx = res.hist_idx;
                    self.hist_draft = res.draft;
                } else if self.input.is_empty() && !self.geom.spans.is_empty() {
                    self.selected_block = self.geom.spans.last().map(|s| s.id.clone());
                    self.focus = Focus::Chat;
                }
            }
            KeyCode::Down => {
                if let Some(res) = history_key(
                    &self.input,
                    self.cursor,
                    self.hist_idx,
                    &self.hist_draft,
                    false,
                    &self.history,
                    prompt_w,
                ) {
                    self.input = res.input;
                    self.cursor = res.cursor;
                    self.hist_idx = res.hist_idx;
                    self.hist_draft = res.draft;
                }
            }
            KeyCode::Left => self.cursor = prev_char_boundary(&self.input, self.cursor),
            KeyCode::Right => self.cursor = next_char_boundary(&self.input, self.cursor),
            KeyCode::Home => self.cursor = 0,
            KeyCode::End => self.cursor = self.input.len(),
            KeyCode::Char('a') if ctrl => self.cursor = 0,
            KeyCode::Char('e') if ctrl => self.cursor = self.input.len(),
            KeyCode::Char('u') if ctrl => {
                let (txt, cur) = delete_line_before(&self.input, self.cursor);
                self.input = txt;
                self.cursor = cur;
            }
            KeyCode::Char('k') if ctrl => {
                if let Some(nl) = self.input[self.cursor..].find('\n') {
                    self.input.drain(self.cursor..self.cursor + nl);
                } else {
                    self.input.truncate(self.cursor);
                }
            }
            KeyCode::Char('w') if ctrl => {
                let (txt, cur) = delete_word_before(&self.input, self.cursor);
                self.input = txt;
                self.cursor = cur;
            }
            KeyCode::Backspace if alt => {
                let (txt, cur) = delete_word_before(&self.input, self.cursor);
                self.input = txt;
                self.cursor = cur;
            }
            KeyCode::Backspace => {
                if self.cursor > 0 {
                    let prev = prev_char_boundary(&self.input, self.cursor);
                    self.input.drain(prev..self.cursor);
                    self.cursor = prev;
                    self.dropdown_idx = 0;
                }
            }
            KeyCode::Delete => {
                if self.cursor < self.input.len() {
                    let next = next_char_boundary(&self.input, self.cursor);
                    self.input.drain(self.cursor..next);
                    self.dropdown_idx = 0;
                }
            }
            KeyCode::Char(c) if !ctrl && !alt => {
                self.input.insert(self.cursor, c);
                self.cursor += c.len_utf8();
                self.dropdown_idx = 0;
            }
            _ => {}
        }
    }

    fn handle_mouse(&mut self, ev: MouseEvent) {
        match ev.kind {
            MouseEventKind::ScrollUp => {
                if let Some(ModalKind::Text { offset, .. }) = self.modal.as_mut() {
                    *offset = offset.saturating_sub(3);
                    return;
                }
                if self.modal.is_none() {
                    let max_sc = self
                        .geom
                        .total_lines
                        .saturating_sub(self.geom.body_area.height as usize);
                    self.scroll_from_bottom = (self.scroll_from_bottom + 3).min(max_sc);
                }
            }
            MouseEventKind::ScrollDown => {
                if let Some(ModalKind::Text { lines, offset, .. }) = self.modal.as_mut() {
                    let max_off = lines.len().saturating_sub(5);
                    *offset = (*offset + 3).min(max_off);
                    return;
                }
                if self.modal.is_none() {
                    self.scroll_from_bottom = self.scroll_from_bottom.saturating_sub(3);
                }
            }
            MouseEventKind::Down(MouseButton::Left) => {
                if self.modal.is_some() {
                    return;
                }
                let pa = self.geom.prompt_area;
                if ev.row >= pa.y && ev.row < pa.y + pa.height {
                    self.focus = Focus::Prompt;
                    return;
                }
                let ba = self.geom.body_area;
                if ev.row >= ba.y && ev.row < ba.y + ba.height {
                    let line_idx = self.geom.view_start + (ev.row - ba.y) as usize;
                    if let Some(sp) = self
                        .geom
                        .spans
                        .iter()
                        .find(|s| line_idx >= s.start && line_idx < s.end)
                        .cloned()
                    {
                        self.selected_block = Some(sp.id.clone());
                        self.focus = Focus::Chat;
                        if sp.toggleable {
                            if self.expanded.contains(&sp.id) {
                                self.expanded.remove(&sp.id);
                            } else {
                                self.expanded.insert(sp.id);
                            }
                        }
                    }
                }
            }
            _ => {}
        }
    }

    fn handle_paste(&mut self, pasted: String) {
        let clean = pasted.replace("\r\n", "\n").replace('\r', "\n");
        if clean.is_empty() {
            return;
        }
        if let Some(ModalKind::Approval(ref mut st)) = self.modal {
            st.pending_hot = None;
            st.confirm_always = None;
            st.typed = true;
            st.note = Some("pasted text goes to input box (a paste never answers)".to_string());
            self.input.insert_str(self.cursor, &clean);
            self.cursor += clean.len();
            return;
        }
        if let Some(ModalKind::Input { value, .. }) = self.modal.as_mut() {
            value.push_str(&clean.replace('\n', ""));
            return;
        }
        if self.modal.is_some() {
            return;
        }
        let trimmed = clean.trim();
        let cand = clean_path_token(trimmed, &self.cwd);
        if is_image_ext(&cand.to_string_lossy()) && cand.is_file() {
            match load_image_attachment(&cand, &self.cwd) {
                Ok(att) => {
                    self.notice(format!("attached {} ({} bytes)", cand.display(), att.bytes), NoticeLevel::Info);
                    self.pending_images.push(att);
                    return;
                }
                Err(e) => self.notice(e, NoticeLevel::Warn),
            }
        }
        self.input.insert_str(self.cursor, &clean);
        self.cursor += clean.len();
    }

    fn handle_agent_event(&mut self, ev: AgentEvent) {
        match ev {
            AgentEvent::SessionReady { session_id, transport } => {
                self.session_id = session_id;
                self.transport_label = transport;
            }
            AgentEvent::ThinkingDelta(delta) => {
                if let Some(Entry::Thought { text, open: true }) = self.entries.last_mut() {
                    text.push_str(&delta);
                } else {
                    push_capped(
                        &mut self.entries,
                        Entry::Thought {
                            text: delta,
                            open: true,
                        },
                    );
                }
            }
            AgentEvent::TextDelta(delta) => {
                if let Some(Entry::Thought { open, .. }) = self.entries.last_mut() {
                    *open = false;
                }
                if let Some(Entry::Assistant { text, open: true }) = self.entries.last_mut() {
                    text.push_str(&delta);
                } else {
                    push_capped(
                        &mut self.entries,
                        Entry::Assistant {
                            text: delta,
                            open: true,
                        },
                    );
                }
            }
            AgentEvent::Stats(st) => {
                self.stats = st;
            }
            AgentEvent::ToolStart { id, name, summary } => {
                for e in &mut self.entries {
                    if let Entry::Assistant { open, .. } | Entry::Thought { open, .. } = e {
                        *open = false;
                    }
                }
                push_capped(
                    &mut self.entries,
                    Entry::Tool {
                        id,
                        name,
                        summary,
                        running: true,
                        ok: true,
                        output: String::new(),
                    },
                );
            }
            AgentEvent::ToolEnd { id, name, ok, output } => {
                let trunc = truncate_output(&output);
                if let Some(Entry::Tool {
                    running,
                    ok: e_ok,
                    output: e_out,
                    ..
                }) = self
                    .entries
                    .iter_mut()
                    .rev()
                    .find(|e| matches!(e, Entry::Tool { id: tid, .. } if tid == &id))
                {
                    *running = false;
                    *e_ok = ok;
                    *e_out = trunc;
                } else {
                    push_capped(
                        &mut self.entries,
                        Entry::Tool {
                            id,
                            name,
                            summary: String::new(),
                            running: false,
                            ok,
                            output: trunc,
                        },
                    );
                }
            }
            AgentEvent::Notice { text, level } => {
                let lvl = match level.as_str() {
                    "error" => NoticeLevel::Error,
                    "warn" => NoticeLevel::Warn,
                    _ => NoticeLevel::Info,
                };
                self.notice(text, lvl);
            }
            AgentEvent::Compacted {
                before_tokens,
                after_tokens,
            } => {
                push_capped(
                    &mut self.entries,
                    Entry::Status {
                        text: format!("Context compacted: {before_tokens} -> {after_tokens} tokens"),
                    },
                );
            }
            AgentEvent::TurnDone {
                prompt_tokens,
                completion_tokens,
                ..
            } => {
                self.total_prompt_tokens = self.total_prompt_tokens.saturating_add(prompt_tokens);
                self.total_completion_tokens =
                    self.total_completion_tokens.saturating_add(completion_tokens);
                self.turns += 1;
                for e in &mut self.entries {
                    if let Entry::Assistant { open, .. } | Entry::Thought { open, .. } = e {
                        *open = false;
                    }
                }
            }
        }
    }
}

pub async fn run_tui(
    cwd: PathBuf,
    cfg: BsConfig,
    resume_id: Option<String>,
    allowed_tools: Option<Vec<String>>,
    disallowed_tools: Vec<String>,
    opts: TuiOpts,
) -> Result<i32, String> {
    let (app_req_tx, mut app_req_rx) =
        mpsc::unbounded_channel::<(ApprovalRequest, oneshot::Sender<ApprovalDecision>)>();
    let approval_cb: ApprovalCallback = Arc::new(move |req| {
        let tx = app_req_tx.clone();
        Box::pin(async move {
            let (resp_tx, resp_rx) = oneshot::channel();
            if tx.send((req, resp_tx)).is_err() {
                return ApprovalDecision::Deny;
            }
            resp_rx.await.unwrap_or(ApprovalDecision::Deny)
        })
    });

    let initial_entries = if let Some(ref rid) = resume_id {
        find_session(rid, Some(&cwd))
            .or_else(|| find_session(rid, None))
            .map(|m| load_entries_from_session(&m.file))
            .unwrap_or_default()
    } else {
        Vec::new()
    };

    let session = AgentSession::start(
        cwd.clone(),
        cfg.clone(),
        resume_id.as_deref(),
        allowed_tools.clone(),
        disallowed_tools.clone(),
        Some(approval_cb.clone()),
    )
    .await?;

    let (ev_tx, mut ev_rx) = mpsc::unbounded_channel::<AgentEvent>();
    let (bg_tx, mut bg_rx) = mpsc::unbounded_channel::<BgResult>();

    if !opts.no_auto_update {
        let cfg_bg = cfg.clone();
        let tx_bg = bg_tx.clone();
        tokio::spawn(async move {
            let notice = startup_notice(&cfg_bg, None).await;
            let _ = tx_bg.send(BgResult::UpdateNotice(notice));
        });
    }

    let branch = git_branch(&cwd);
    let mut state = TuiState {
        cfg: session.cfg.clone(),
        cwd: cwd.clone(),
        branch,
        opts: opts.clone(),
        session_id: session.session_id.clone(),
        session_file: session.session_file.clone(),
        transport_label: session.transport_label.clone(),
        stats: session.last_stats.clone(),
        total_prompt_tokens: session.total_prompt_tokens,
        total_completion_tokens: session.total_completion_tokens,
        turns: session.turns,
        session: Some(session),
        entries: initial_entries,
        expanded: BTreeSet::new(),
        expand_all: false,
        focus: Focus::Prompt,
        selected_block: None,
        scroll_from_bottom: 0,
        input: String::new(),
        cursor: 0,
        history: Vec::new(),
        hist_idx: -1,
        hist_draft: String::new(),
        stash: None,
        pending_images: Vec::new(),
        queue: Vec::new(),
        queue_idx: -1,
        dropdown_idx: 0,
        modal: None,
        picker_action: None,
        input_action: None,
        modal_armed_at: None,
        pending_approvals: Vec::new(),
        active_approval_tx: None,
        toast: None,
        last_ctrl_c: None,
        last_esc: None,
        tick: 0,
        screen_minimal: false,
        session_pin_model: false,
        session_pin_effort: false,
        allowed_tools,
        disallowed_tools,
        approval_cb,
        should_quit: false,
        mouse_active: opts.fullscreen && opts.mouse,
        geom: LayoutGeometry::default(),
        dash_sessions: Vec::new(),
        running: None,
        ev_tx,
        bg_tx,
    };

    if let Some(ref p) = opts.initial_prompt {
        state.start_turn(p.clone(), opts.initial_images.clone());
    } else if !opts.initial_images.is_empty() {
        state.pending_images = opts.initial_images.clone();
    }

    // Terminal initialization
    enable_raw_mode().map_err(|e| format!("raw mode: {e}"))?;
    let mut stdout = io::stdout();
    if opts.fullscreen {
        execute!(stdout, EnterAlternateScreen).map_err(|e| format!("alt screen: {e}"))?;
        if opts.mouse {
            let _ = execute!(stdout, EnableMouseCapture);
        }
    }
    let mut guard = TerminalGuard {
        fullscreen: opts.fullscreen,
        mouse_on: opts.fullscreen && opts.mouse,
    };

    let mut terminal = if opts.fullscreen {
        Terminal::new(CrosstermBackend::new(stdout)).map_err(|e| format!("terminal: {e}"))?
    } else {
        let (_, rows) = crossterm::terminal::size().unwrap_or((100, 30));
        let inline_h = rows.saturating_sub(1).clamp(12, 28);
        Terminal::with_options(
            CrosstermBackend::new(stdout),
            TerminalOptions {
                viewport: Viewport::Inline(inline_h),
            },
        )
        .map_err(|e| format!("inline terminal: {e}"))?
    };

    let mut events = EventStream::new();
    let mut ticker = tokio::time::interval(Duration::from_millis(80));
    ticker.set_missed_tick_behavior(tokio::time::MissedTickBehavior::Skip);

    while !state.should_quit {
        guard.set_mouse(state.mouse_active);
        if let Some((_, until)) = &state.toast {
            if Instant::now() >= *until {
                state.toast = None;
            }
        }

        // Poll approval hold window
        if let Some(ModalKind::Approval(ref mut st)) = state.modal {
            if let Some(dec) = st.poll_window(Instant::now()) {
                state.resolve_approval(dec);
            }
        }

        // Check completed running turn
        let finished = state
            .running
            .as_ref()
            .is_some_and(|r| r.handle.is_finished());
        if finished {
            if let Some(rt) = state.running.take() {
                if let Ok((sess, outcome)) = rt.handle.await {
                    state.sync_from_session(&sess);
                    state.session = Some(sess);
                    state.settle_running_tools();
                    if let Some(Err((_code, msg))) = outcome {
                        state.notice(msg, NoticeLevel::Error);
                    }
                    if !state.queue.is_empty() && !state.should_quit {
                        let next = state.queue.remove(0);
                        state.queue_idx = -1;
                        state.start_turn(next.text, next.images);
                    }
                }
            }
        }

        // Draw frame
        let cwd_disp = tildify(&state.cwd);
        let attach_lbl = if state.pending_images.is_empty() {
            None
        } else {
            Some(
                state
                    .pending_images
                    .iter()
                    .map(|a| {
                        let name = a
                            .path
                            .as_ref()
                            .and_then(|p| p.file_name())
                            .and_then(|s| s.to_str())
                            .unwrap_or("image");
                        format!("{name} ({} KB)", (a.bytes / 1024).max(1))
                    })
                    .collect::<Vec<_>>()
                    .join(" · "),
            )
        };
        let queued_texts: Vec<String> = state.queue.iter().map(|q| q.text.clone()).collect();
        let dropdown = if state.modal.is_none() {
            build_dropdown_rows(&state.input, &state.cfg)
        } else {
            Vec::new()
        };
        let turn_elapsed = state
            .running
            .as_ref()
            .map(|r| r.started_at.elapsed().as_millis() as u64)
            .unwrap_or(0);

        let view = RenderView {
            cfg: &state.cfg,
            cwd_display: &cwd_disp,
            branch: &state.branch,
            transport_label: &state.transport_label,
            session_id: &state.session_id,
            stats: &state.stats,
            total_prompt_tokens: state.total_prompt_tokens,
            total_completion_tokens: state.total_completion_tokens,
            busy: state.is_busy(),
            turn_elapsed_ms: turn_elapsed,
            tick: state.tick,
            ascii: state.opts.ascii,
            screen_minimal: state.screen_minimal,
            focus: state.focus,
            entries: &state.entries,
            expanded: &state.expanded,
            expand_all: state.expand_all,
            selected_block: state.selected_block.as_deref(),
            scroll_from_bottom: state.scroll_from_bottom,
            input: &state.input,
            cursor: state.cursor,
            attachments_label: attach_lbl.as_deref(),
            queued: &queued_texts,
            queue_idx: state.queue_idx,
            dropdown: &dropdown,
            dropdown_idx: state.dropdown_idx,
            modal: state.modal.as_ref(),
            toast: state.toast.as_ref().map(|(t, _)| t.as_str()),
            dash_sessions: &state.dash_sessions,
        };
        let geom = terminal
            .draw(|f| {
                state.geom = render_ui(f, &view);
            })
            .map_err(|e| format!("draw: {e}"))?;
        let _ = geom;

        let term_size = terminal.size().unwrap_or_default();

        tokio::select! {
            maybe_ev = events.next() => {
                match maybe_ev {
                    Some(Ok(Event::Key(k))) => state.handle_key(k, term_size.width, term_size.height),
                    Some(Ok(Event::Mouse(m))) => state.handle_mouse(m),
                    Some(Ok(Event::Paste(p))) => state.handle_paste(p),
                    Some(Ok(Event::Resize(_, _))) => {}
                    Some(Err(_)) | None => state.should_quit = true,
                    _ => {}
                }
            }
            Some(aev) = ev_rx.recv() => {
                state.handle_agent_event(aev);
                while let Ok(more) = ev_rx.try_recv() {
                    state.handle_agent_event(more);
                }
            }
            Some((req, resp_tx)) = app_req_rx.recv() => {
                state.push_approval(req, resp_tx);
            }
            Some(bg) = bg_rx.recv() => {
                match bg {
                    BgResult::UpdateNotice(Some(msg)) => state.notice(msg, NoticeLevel::Info),
                    BgResult::UpdateNotice(None) => {}
                    BgResult::ModalLines { title, lines } => state.open_text_modal(title, lines),
                    BgResult::Notice { text, level } => state.notice(text, level),
                }
            }
            _ = ticker.tick() => {
                state.tick = state.tick.wrapping_add(1);
            }
        }
    }

    // Clean shutdown
    if let Some(tx) = state.active_approval_tx.take() {
        let _ = tx.send(ApprovalDecision::Deny);
    }
    for (_, tx) in state.pending_approvals.drain(..) {
        let _ = tx.send(ApprovalDecision::Deny);
    }
    state.cancel_turn();
    let sid = state.session_id.clone();
    let cfg_final = state.cfg.clone();
    if let Some(mut sess) = state.session.take() {
        sess.shutdown().await;
    }

    let has_auto_sync = cfg_final
        .peers
        .as_ref()
        .is_some_and(|m| m.values().any(|p| p.auto_sync == Some(true)));
    if !sid.is_empty() && has_auto_sync {
        let _ = tokio::time::timeout(
            Duration::from_secs(3),
            sync_single_session_to_peers(&sid, &cfg_final),
        )
        .await;
    }

    drop(terminal);
    drop(guard);
    Ok(0)
}

fn tildify(p: &Path) -> String {
    let s = p.to_string_lossy();
    if let Some(home) = dirs::home_dir() {
        let h = home.to_string_lossy();
        if s == *h {
            return "~".to_string();
        }
        if let Some(rest) = s.strip_prefix(h.as_ref()) {
            if rest.starts_with('/') {
                return format!("~{rest}");
            }
        }
    }
    s.to_string()
}

fn short_id(id: &str) -> &str {
    &id[..id.len().min(8)]
}

fn git_branch(cwd: &Path) -> String {
    Command::new("git")
        .args(["rev-parse", "--abbrev-ref", "HEAD"])
        .current_dir(cwd)
        .stdout(Stdio::piped())
        .stderr(Stdio::null())
        .output()
        .ok()
        .filter(|o| o.status.success())
        .map(|o| String::from_utf8_lossy(&o.stdout).trim().to_string())
        .unwrap_or_default()
}

fn kv_line(k: &str, v: &str) -> Line<'static> {
    Line::from(vec![
        Span::styled(format!("  {:<12}", k), fg(CYAN)),
        Span::styled(v.to_string(), fg(FG)),
    ])
}

fn doc_row(ok: bool, msg: &str) -> Line<'static> {
    Line::from(vec![
        Span::styled(
            if ok { "  ok    " } else { "  warn  " },
            fg(if ok { GREEN } else { YELLOW }),
        ),
        Span::styled(msg.to_string(), fg(FG)),
    ])
}

fn copy_to_clipboard(text: &str) -> Result<&'static str, String> {
    #[cfg(target_os = "macos")]
    let cmds: &[(&str, &[&str])] = &[("pbcopy", &[])];
    #[cfg(not(target_os = "macos"))]
    let cmds: &[(&str, &[&str])] = &[
        ("wl-copy", &[]),
        ("xclip", &["-selection", "clipboard"]),
        ("xsel", &["--clipboard", "--input"]),
    ];
    for (bin, args) in cmds {
        if let Ok(mut child) = Command::new(bin)
            .args(*args)
            .stdin(Stdio::piped())
            .stdout(Stdio::null())
            .stderr(Stdio::null())
            .spawn()
        {
            if let Some(mut stdin) = child.stdin.take() {
                let _ = stdin.write_all(text.as_bytes());
            }
            if child.wait().is_ok_and(|s| s.success()) {
                return Ok(*bin);
            }
        }
    }
    Err("clipboard tool not found (wl-copy / xclip / xsel / pbcopy); use `/copy 1 <file>`".into())
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, Ordering};

    fn test_state() -> TuiState {
        let (ev_tx, _) = mpsc::unbounded_channel();
        let (bg_tx, _) = mpsc::unbounded_channel();
        let cb: ApprovalCallback = Arc::new(|_| Box::pin(async { ApprovalDecision::Deny }));
        TuiState {
            cfg: BsConfig::default(),
            cwd: std::env::temp_dir(),
            branch: "main".to_string(),
            opts: TuiOpts::default(),
            session: None,
            session_id: "test-session-1234".to_string(),
            session_file: PathBuf::from("/tmp/test-session"),
            transport_label: "direct".to_string(),
            stats: LiveStats::default(),
            total_prompt_tokens: 100,
            total_completion_tokens: 50,
            turns: 1,
            entries: Vec::new(),
            expanded: BTreeSet::new(),
            expand_all: false,
            focus: Focus::Prompt,
            selected_block: None,
            scroll_from_bottom: 0,
            input: String::new(),
            cursor: 0,
            history: Vec::new(),
            hist_idx: -1,
            hist_draft: String::new(),
            stash: None,
            pending_images: Vec::new(),
            queue: Vec::new(),
            queue_idx: -1,
            dropdown_idx: 0,
            modal: None,
            picker_action: None,
            input_action: None,
            modal_armed_at: None,
            pending_approvals: Vec::new(),
            active_approval_tx: None,
            toast: None,
            last_ctrl_c: None,
            last_esc: None,
            tick: 0,
            screen_minimal: false,
            session_pin_model: false,
            session_pin_effort: false,
            allowed_tools: None,
            disallowed_tools: Vec::new(),
            approval_cb: cb,
            should_quit: false,
            mouse_active: false,
            geom: LayoutGeometry::default(),
            dash_sessions: Vec::new(),
            running: None,
            ev_tx,
            bg_tx,
        }
    }

    #[test]
    fn slash_command_dispatch_covers_modes_overlays_and_quit() {
        let mut st = test_state();

        st.run_slash("/?");
        assert!(matches!(st.modal, Some(ModalKind::Text { .. })));
        st.modal = None;

        st.run_slash("/shortcuts");
        assert!(matches!(st.modal, Some(ModalKind::Text { .. })));
        st.modal = None;

        st.run_slash("/privacy");
        assert!(matches!(st.modal, Some(ModalKind::Text { .. })));
        st.modal = None;

        st.run_slash("/docs commands");
        assert!(matches!(st.modal, Some(ModalKind::Text { .. })));
        st.modal = None;

        st.run_slash("/tutorial");
        assert!(matches!(st.modal, Some(ModalKind::Text { .. })));
        st.modal = None;

        st.run_slash("/plan");
        assert_eq!(st.cfg.mode, "plan");

        // Leaving plan mode opens confirmation picker with No preselected
        st.run_slash("/ask");
        assert!(matches!(
            st.modal,
            Some(ModalKind::Picker { index: 0, .. })
        ));
        st.modal = None;

        // Direct quit aliases
        st.run_slash("/q");
        assert!(st.should_quit);
    }

    #[test]
    fn keymap_shift_tab_cycles_and_ctrl_o_toggles_blocks() {
        let mut st = test_state();
        assert_eq!(st.cfg.mode, "ask");
        st.handle_key(KeyEvent::new(KeyCode::BackTab, KeyModifiers::SHIFT), 100, 30);
        assert_eq!(st.cfg.mode, "plan");

        // Ctrl+O toggles thinking/tool block expansion
        assert!(!st.expand_all);
        st.handle_key(KeyEvent::new(KeyCode::Char('o'), KeyModifiers::CONTROL), 100, 30);
        assert!(st.expand_all);
        st.handle_key(KeyEvent::new(KeyCode::Char('o'), KeyModifiers::CONTROL), 100, 30);
        assert!(!st.expand_all);
    }

    #[test]
    fn approval_modal_receives_and_resolves_channel() {
        let mut st = test_state();
        let (tx, mut rx) = oneshot::channel();
        st.push_approval(
            ApprovalRequest {
                tool: "bash".into(),
                kind: "shell".into(),
                target: "echo hi".into(),
                preview: Some("+echo hi".into()),
                reasons: vec!["shell command".into()],
            },
            tx,
        );
        assert!(matches!(st.modal, Some(ModalKind::Approval(_))));
        // Pressing Esc immediately denies
        st.handle_key(KeyEvent::new(KeyCode::Esc, KeyModifiers::NONE), 100, 30);
        assert!(st.modal.is_none());
        assert_eq!(rx.try_recv().unwrap(), ApprovalDecision::Deny);
    }

    #[test]
    fn brand_check_no_forbidden_words_in_tui_sources() {
        let files = [
            include_str!("mod.rs"),
            include_str!("theme.rs"),
            include_str!("commands.rs"),
            include_str!("keymap.rs"),
            include_str!("transcript.rs"),
            include_str!("render.rs"),
        ];
        let a = ["g", "r", "o", "k"].concat();
        let b = ["x", "a", "i"].concat();
        let _flag = AtomicBool::new(false);
        for (idx, content) in files.iter().enumerate() {
            let low = content.to_ascii_lowercase();
            assert!(!low.contains(&a), "forbidden word A in tui file {idx}");
            assert!(!low.contains(&b), "forbidden word B in tui file {idx}");
        }
        assert!(Ordering::SeqCst == Ordering::SeqCst);
    }
}
