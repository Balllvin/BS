use crate::brand::{LOGO, LOGO_ASCII, NAME, SUBTITLE, VERSION};
use crate::config::{BsConfig, effort_label, get_mode};
use crate::local_opt::LiveStats;
use crate::models::{context_window_for, wire_model};
use crate::tui::commands::{COMMANDS, match_commands};
use crate::tui::keymap::{ApprovalDialogState, Focus};
use crate::tui::theme::*;
use crate::tui::transcript::{
    BlockSpan, Entry, NoticeLevel, cell_safe, fmt_duration, fmt_tokens, render_transcript, spinner,
};
use ratatui::Frame;
use ratatui::layout::{Constraint, Direction, Layout, Rect};
use ratatui::style::{Modifier, Style};
use ratatui::text::{Line, Span};
use ratatui::widgets::{Block, BorderType, Borders, Clear, Paragraph, Wrap};
use std::collections::BTreeSet;

#[derive(Clone, Debug)]
pub struct PickItem {
    pub label: String,
    pub value: String,
    pub hint: String,
    pub group: bool,
}

#[derive(Clone, Debug)]
pub enum ModalKind {
    Approval(ApprovalDialogState),
    Picker {
        title: String,
        body: Option<String>,
        items: Vec<PickItem>,
        index: usize,
        dashboard: bool,
    },
    Input {
        title: String,
        body: Vec<String>,
        hint: String,
        value: String,
        secret: bool,
        error: Option<String>,
        busy: bool,
    },
    Text {
        title: String,
        lines: Vec<Line<'static>>,
        offset: usize,
    },
}

#[derive(Clone, Debug)]
pub struct DashSessionRow {
    pub id: String,
    pub title: String,
    pub cwd: String,
    pub age: String,
}

#[derive(Clone, Debug)]
pub struct DropdownRow {
    pub left: String,
    pub right: String,
}

pub struct RenderView<'a> {
    pub cfg: &'a BsConfig,
    pub cwd_display: &'a str,
    pub branch: &'a str,
    pub transport_label: &'a str,
    pub session_id: &'a str,
    pub stats: &'a LiveStats,
    pub total_prompt_tokens: u64,
    pub total_completion_tokens: u64,
    pub busy: bool,
    pub turn_elapsed_ms: u64,
    pub tick: usize,
    pub ascii: bool,
    pub screen_minimal: bool,
    pub focus: Focus,
    pub entries: &'a [Entry],
    pub expanded: &'a BTreeSet<String>,
    pub expand_all: bool,
    pub selected_block: Option<&'a str>,
    pub scroll_from_bottom: usize,
    pub input: &'a str,
    pub cursor: usize,
    pub attachments_label: Option<&'a str>,
    pub queued: &'a [String],
    pub queue_idx: isize,
    pub dropdown: &'a [DropdownRow],
    pub dropdown_idx: usize,
    pub modal: Option<&'a ModalKind>,
    pub toast: Option<&'a str>,
    pub dash_sessions: &'a [DashSessionRow],
}

#[derive(Clone, Debug, Default)]
pub struct LayoutGeometry {
    pub body_area: Rect,
    pub prompt_area: Rect,
    pub queue_area: Rect,
    pub spans: Vec<BlockSpan>,
    pub total_lines: usize,
    pub view_start: usize,
    pub clamped_scroll: usize,
}

pub fn render_ui(frame: &mut Frame<'_>, view: &RenderView<'_>) -> LayoutGeometry {
    let area = frame.area();
    let w = area.width.max(20);
    let h = area.height.max(10);

    // Compute prompt height (1..=6 inner lines + 2 borders)
    let prompt_lines = compute_prompt_lines(view.input, view.cursor, (w as usize).saturating_sub(6), view.focus == Focus::Prompt && view.modal.is_none());
    let prompt_max = (h as usize / 3).clamp(3, 8);
    let visible_prompt = prompt_lines.len().min(prompt_max);
    let prompt_h = (visible_prompt + 2) as u16;

    let drop_h = if view.modal.is_none() && !view.dropdown.is_empty() {
        view.dropdown.len().min(8) as u16 + 2
    } else {
        0
    };
    let attach_h = if view.attachments_label.is_some() { 1 } else { 0 };
    let queue_h = if !view.queued.is_empty() {
        (view.queued.len().min(4) + 1) as u16
    } else {
        0
    };
    let busy_h = if view.busy { 1 } else { 0 };

    let chunks = Layout::default()
        .direction(Direction::Vertical)
        .constraints([
            Constraint::Length(1),        // 0: top status bar
            Constraint::Min(3),           // 1: chat viewport / welcome / modal
            Constraint::Length(drop_h),   // 2: slash/model/effort dropdown
            Constraint::Length(busy_h),   // 3: live spinner telemetry line
            Constraint::Length(queue_h),  // 4: queued prompts
            Constraint::Length(attach_h), // 5: image attachments line
            Constraint::Length(prompt_h), // 6: multiline prompt box
            Constraint::Length(1),        // 7: bottom footer hints
        ])
        .split(area);

    render_status_bar(frame, chunks[0], view);

    let mut geom = LayoutGeometry {
        body_area: chunks[1],
        prompt_area: chunks[6],
        queue_area: chunks[4],
        ..Default::default()
    };

    let has_chat = view.entries.iter().any(|e| !matches!(e, Entry::Notice { .. }));
    if !has_chat {
        render_welcome(frame, chunks[1], view);
    } else {
        let (lines, spans) = render_transcript(
            view.entries,
            (chunks[1].width as usize).saturating_sub(1),
            view.tick,
            view.expand_all,
            view.expanded,
            if view.focus == Focus::Chat {
                view.selected_block
            } else {
                None
            },
        );
        let body_h = chunks[1].height as usize;
        let total = lines.len();
        let max_scroll = total.saturating_sub(body_h);
        let scroll = view.scroll_from_bottom.min(max_scroll);
        let end = total.saturating_sub(scroll);
        let start = end.saturating_sub(body_h);
        let slice: Vec<Line<'static>> = lines[start..end].to_vec();
        frame.render_widget(Paragraph::new(slice), chunks[1]);

        geom.spans = spans;
        geom.total_lines = total;
        geom.view_start = start;
        geom.clamped_scroll = scroll;
    }

    if drop_h > 0 {
        render_dropdown(frame, chunks[2], view.dropdown, view.dropdown_idx);
    }
    if busy_h > 0 {
        render_busy_line(frame, chunks[3], view);
    }
    if queue_h > 0 {
        render_queue_lines(frame, chunks[4], view.queued, view.queue_idx);
    }
    if attach_h > 0 {
        if let Some(lbl) = view.attachments_label {
            let line = Line::from(vec![
                Span::styled("  ⧉ ", fg(TEAL)),
                Span::styled(lbl.to_string(), fg(FG_DARK)),
                Span::styled("   /image clear", fg(DARK3)),
            ]);
            frame.render_widget(Paragraph::new(line), chunks[5]);
        }
    }

    render_prompt_box(frame, chunks[6], view, &prompt_lines, visible_prompt);
    render_footer(frame, chunks[7], view);

    if let Some(modal) = view.modal {
        let target_area = match modal {
            ModalKind::Approval(_) | ModalKind::Input { .. } => chunks[1],
            ModalKind::Picker { dashboard: false, .. } => chunks[1],
            _ => area,
        };
        render_modal(frame, target_area, modal, view);
    }

    geom
}

fn render_status_bar(frame: &mut Frame<'_>, area: Rect, view: &RenderView<'_>) {
    let mode = get_mode(&view.cfg.mode);
    let wired = wire_model(&view.cfg.provider, &view.cfg.model, &view.cfg.model_variant);
    let target = format!("{}:{}", view.cfg.provider, wired);
    let transport = if view.transport_label.is_empty() {
        "direct"
    } else {
        view.transport_label
    };

    let ctx_size = context_window_for(&view.cfg.provider, &view.cfg.model, view.cfg) as u64;
    let ctx_used = view
        .stats
        .prompt_tokens
        .unwrap_or(0)
        .saturating_add(view.stats.completion_tokens.unwrap_or(0));
    let ctx_str = if ctx_used > 0 {
        format!("{}/{}", fmt_tokens(ctx_used), fmt_tokens(ctx_size))
    } else {
        format!("0/{}", fmt_tokens(ctx_size))
    };

    // Build right-side spans (telemetry + mode pill) so they are always visible.
    let mut right: Vec<Span<'static>> = Vec::new();
    if let Some(ttft) = view.stats.ttft_ms {
        let s = if ttft >= 1000.0 {
            format!("{:.1}s", ttft / 1000.0)
        } else {
            format!("{}ms", ttft.round() as u64)
        };
        right.push(Span::styled("TTFT ", fg(COMMENT)));
        right.push(Span::styled(s, fg(FG_DARK)));
        right.push(Span::styled(" │ ", fg(GUTTER)));
    }
    if let Some(tps) = view.stats.tok_per_sec {
        right.push(Span::styled(format!("{:.0} tok/s", tps), fg(TEAL)));
        right.push(Span::styled(" │ ", fg(GUTTER)));
    }
    if let Some(cache) = view.stats.cache_pct {
        right.push(Span::styled("cache ", fg(COMMENT)));
        right.push(Span::styled(
            format!("{cache}%"),
            fg(if cache >= 70 { GREEN } else { YELLOW }),
        ));
        right.push(Span::styled(" │ ", fg(GUTTER)));
    }
    right.push(Span::styled("ctx ", fg(COMMENT)));
    right.push(Span::styled(ctx_str, fg(FG_DARK)));
    right.push(Span::raw(" "));
    right.push(Span::styled(
        format!(" {} ", mode.label),
        Style::default()
            .fg(BG)
            .bg(mode_color(mode.id))
            .add_modifier(Modifier::BOLD),
    ));

    let total_w = area.width as usize;
    let mut right_w: usize = right.iter().map(|s| s.content.chars().count()).sum();
    // If terminal is very narrow, drop optional telemetry from the left of right-side, keeping mode pill.
    while right_w + 14 > total_w && right.len() > 2 {
        right.remove(0);
        right_w = right.iter().map(|s| s.content.chars().count()).sum();
    }

    let badge = format!(" {NAME} v{VERSION} ");
    let transport_tag = format!(" [{transport}]");
    let fixed_left_w = badge.chars().count() + 1 + transport_tag.chars().count() + 1;
    let max_target_w = total_w.saturating_sub(right_w + fixed_left_w);
    let shown_target = if target.chars().count() > max_target_w && max_target_w >= 4 {
        let mut s: String = target.chars().take(max_target_w - 1).collect();
        s.push('…');
        s
    } else if max_target_w < 4 {
        String::new()
    } else {
        target
    };

    let mut spans = vec![
        Span::styled(
            badge,
            Style::default().fg(BG).bg(GREEN).add_modifier(Modifier::BOLD),
        ),
        Span::raw(" "),
    ];
    if !shown_target.is_empty() {
        spans.push(Span::styled(shown_target, bold(TEAL)));
    }
    spans.push(Span::styled(
        transport_tag,
        fg(if transport == "peerd-tls" {
            CYAN
        } else if transport == "ssh" {
            MAGENTA
        } else {
            DARK5
        }),
    ));
    let left_w: usize = spans.iter().map(|s| s.content.chars().count()).sum();
    let pad = total_w.saturating_sub(left_w + right_w).max(1);
    spans.push(Span::raw(" ".repeat(pad)));
    spans.extend(right);

    let bar = Paragraph::new(Line::from(spans)).style(Style::default().bg(BG_MAIN));
    frame.render_widget(bar, area);
}

fn render_welcome(frame: &mut Frame<'_>, area: Rect, view: &RenderView<'_>) {
    let logo = if view.ascii { LOGO_ASCII } else { LOGO };
    let box_w = area.width.min(88).max(36);
    let side = box_w >= 58;
    let card_h = if side {
        (logo.len().max(7) + 4) as u16
    } else {
        (logo.len() + 10) as u16
    }
    .min(area.height.saturating_sub(1));

    let x = area.x + area.width.saturating_sub(box_w) / 2;
    let y = area.y + area.height.saturating_sub(card_h + 4) / 3;
    let card = Rect::new(x, y, box_w, card_h);

    let block = Block::default()
        .borders(Borders::ALL)
        .border_type(BorderType::Rounded)
        .border_style(fg(GUTTER));
    let inner = block.inner(card);
    frame.render_widget(block, card);

    let wired = wire_model(&view.cfg.provider, &view.cfg.model, &view.cfg.model_variant);
    let info_lines = vec![
        Line::from(vec![
            Span::styled(NAME, bold(FG)),
            Span::styled(format!("  v{VERSION}"), fg(DARK5)),
        ]),
        Line::from(vec![Span::styled(
            format!("{}:{} · {}", view.cfg.provider, wired, view.cwd_display),
            fg(DARK5),
        )]),
        Line::default(),
        Line::from(vec![
            Span::styled("New session       ", fg(FG)),
            Span::styled("ctrl+n", fg(DARK5)),
        ]),
        Line::from(vec![
            Span::styled("Resume session    ", fg(FG)),
            Span::styled("ctrl+r", fg(DARK5)),
        ]),
        Line::from(vec![
            Span::styled("Changelog         ", fg(FG)),
            Span::styled("/changelog", fg(DARK5)),
        ]),
        Line::from(vec![
            Span::styled("Quit              ", fg(FG)),
            Span::styled("ctrl+q", fg(DARK5)),
        ]),
    ];

    if side {
        let logo_w = logo.iter().map(|s| s.chars().count()).max().unwrap_or(16) as u16 + 3;
        let cols = Layout::default()
            .direction(Direction::Horizontal)
            .constraints([Constraint::Length(logo_w), Constraint::Min(10)])
            .split(inner);
        let logo_lines: Vec<Line<'static>> = logo
            .iter()
            .enumerate()
            .map(|(i, l)| Line::from(Span::styled(*l, fg(if i < 3 { TEAL } else { BLUE1 }))))
            .collect();
        frame.render_widget(Paragraph::new(logo_lines), cols[0]);
        frame.render_widget(Paragraph::new(info_lines), cols[1]);
    } else {
        let mut all: Vec<Line<'static>> = logo
            .iter()
            .enumerate()
            .map(|(i, l)| Line::from(Span::styled(*l, fg(if i < 3 { TEAL } else { BLUE1 }))))
            .collect();
        all.push(Line::default());
        all.extend(info_lines);
        frame.render_widget(Paragraph::new(all), inner);
    }

    // Subtitle / tips / startup notices below hero card
    let below_y = card.y + card.height + 1;
    if below_y < area.y + area.height {
        let mut below_lines: Vec<Line<'static>> = vec![Line::from(Span::styled(SUBTITLE, fg(DARK5)))];
        if view.cfg.show_tips {
            below_lines.push(Line::from(vec![
                Span::styled("tip ", fg(TEAL)),
                Span::styled(
                    "Shift+Tab cycles mode · ! runs shell · Ctrl+O expands blocks · Ctrl+. shortcuts",
                    fg(DARK5),
                ),
            ]));
        }
        for e in view.entries {
            if let Entry::Notice { text, level } = e {
                let c = match level {
                    NoticeLevel::Error => RED,
                    NoticeLevel::Warn => YELLOW,
                    NoticeLevel::Info => DARK5,
                };
                below_lines.push(Line::from(Span::styled(
                    format!("{} {}", if *level == NoticeLevel::Info { "·" } else { "!" }, text),
                    fg(c),
                )));
            }
        }
        let below_rect = Rect::new(
            card.x,
            below_y,
            box_w,
            (area.y + area.height).saturating_sub(below_y),
        );
        frame.render_widget(
            Paragraph::new(below_lines).wrap(Wrap { trim: false }),
            below_rect,
        );
    }
}

fn render_dropdown(
    frame: &mut Frame<'_>,
    area: Rect,
    rows: &[DropdownRow],
    selected: usize,
) {
    let max_show = (area.height as usize).saturating_sub(2).max(1);
    let sel = selected.min(rows.len().saturating_sub(1));
    let start = sel.saturating_sub(max_show / 2).min(rows.len().saturating_sub(max_show));
    let lines: Vec<Line<'static>> = rows
        .iter()
        .enumerate()
        .skip(start)
        .take(max_show)
        .map(|(i, r)| {
            let active = i == sel;
            Line::from(vec![
                Span::styled(
                    if active { "❯ " } else { "  " },
                    bold(if active { TEAL } else { DARK5 }),
                ),
                Span::styled(
                    format!("{:<20}", r.left),
                    if active { bold(YELLOW) } else { fg(YELLOW) },
                ),
                Span::styled(
                    r.right.clone(),
                    fg(if active { FG } else { COMMENT }),
                ),
            ])
        })
        .collect();
    let block = Block::default()
        .borders(Borders::ALL)
        .border_type(BorderType::Rounded)
        .border_style(fg(PROMPT_BORDER));
    frame.render_widget(Paragraph::new(lines).block(block), area);
}

fn render_busy_line(frame: &mut Frame<'_>, area: Rect, view: &RenderView<'_>) {
    let mut spans = vec![
        Span::styled(" ↳ ", fg(COMMENT)),
        Span::styled(format!("{} ", spinner(view.tick)), fg(MAGENTA)),
        Span::styled("Working ", fg(FG_DARK)),
        Span::styled(fmt_duration(view.turn_elapsed_ms), fg(COMMENT)),
    ];
    if let Some(tps) = view.stats.tok_per_sec {
        spans.push(Span::styled(format!(" · {:.0} tok/s", tps), fg(TEAL)));
    }
    if let Some(ttft) = view.stats.ttft_ms {
        spans.push(Span::styled(
            format!(" · ttft {}ms", ttft.round() as u64),
            fg(COMMENT),
        ));
    }
    spans.push(Span::styled(" · Ctrl+C/X to stop", fg(DARK3)));
    frame.render_widget(Paragraph::new(Line::from(spans)), area);
}

fn render_queue_lines(
    frame: &mut Frame<'_>,
    area: Rect,
    queued: &[String],
    q_idx: isize,
) {
    let mut lines = vec![Line::from(Span::styled(
        format!(
            "  {} queued · sends when turn finishes (Enter on empty prompt or Ctrl+O sends now)",
            queued.len()
        ),
        fg(YELLOW),
    ))];
    for (i, q) in queued.iter().take(3).enumerate() {
        let sel = q_idx >= 0 && q_idx as usize == i;
        let preview = q.replace('\n', " ⏎ ");
        lines.push(Line::from(vec![
            Span::styled(if sel { "❯ " } else { "  " }, fg(if sel { TEAL } else { DARK5 })),
            Span::styled(
                preview.chars().take(72).collect::<String>(),
                fg(if sel { TEAL } else { DARK5 }),
            ),
            if sel {
                Span::styled("  Enter:send · e:edit · x:remove", fg(COMMENT))
            } else {
                Span::raw("")
            },
        ]));
    }
    frame.render_widget(Paragraph::new(lines), area);
}

fn compute_prompt_lines(
    input: &str,
    cursor: usize,
    text_w: usize,
    active_cursor: bool,
) -> Vec<Line<'static>> {
    let w = text_w.max(12);
    let c = cursor.min(input.len());
    let before = &input[..c];
    let after = &input[c..];
    let (at_ch, rest_after) = if let Some(first) = after.chars().next() {
        (first, &after[first.len_utf8()..])
    } else {
        (' ', "")
    };

    // Build visual lines with embedded cursor highlight
    let mut combined = Vec::<(String, Style)>::new();
    if !before.is_empty() {
        combined.push((before.to_string(), fg(FG)));
    }
    let cursor_style = if active_cursor {
        Style::default().fg(BG).bg(FG_DARK)
    } else {
        fg(FG)
    };
    if at_ch == '\n' {
        combined.push((" ".to_string(), cursor_style));
        combined.push(("\n".to_string(), fg(FG)));
    } else {
        combined.push((at_ch.to_string(), cursor_style));
    }
    if !rest_after.is_empty() {
        combined.push((rest_after.to_string(), fg(FG)));
    }

    let mut rows: Vec<Line<'static>> = Vec::new();
    let mut cur_spans: Vec<Span<'static>> = vec![Span::styled(
        "❯ ",
        bold(if active_cursor { TEAL } else { DARK3 }),
    )];
    let mut cur_col = 0usize;

    for (seg_str, st) in combined {
        for ch in seg_str.chars() {
            if ch == '\n' {
                rows.push(Line::from(cur_spans));
                cur_spans = vec![Span::raw("  ")];
                cur_col = 0;
                continue;
            }
            if cur_col >= w {
                rows.push(Line::from(cur_spans));
                cur_spans = vec![Span::raw("  ")];
                cur_col = 0;
            }
            cur_spans.push(Span::styled(ch.to_string(), st));
            cur_col += 1;
        }
    }
    rows.push(Line::from(cur_spans));
    rows
}

fn render_prompt_box(
    frame: &mut Frame<'_>,
    area: Rect,
    view: &RenderView<'_>,
    all_lines: &[Line<'static>],
    visible_h: usize,
) {
    let mode = get_mode(&view.cfg.mode);
    let wired = wire_model(&view.cfg.provider, &view.cfg.model, &view.cfg.model_variant);
    let eff = effort_label(&view.cfg.effort);
    let title_bottom = Line::from(vec![
        Span::styled(format!(" {} · {} ", view.cfg.provider, wired), fg(TEAL)),
        Span::styled(format!("({eff}) "), fg(COMMENT)),
        Span::styled(format!("{} ", mode.label.to_lowercase()), fg(mode_color(mode.id))),
    ]);

    let border_c = if view.modal.is_none() && view.focus == Focus::Prompt && !view.busy {
        PROMPT_BORDER_ACTIVE
    } else {
        PROMPT_BORDER
    };

    let block = Block::default()
        .borders(Borders::ALL)
        .border_type(BorderType::Rounded)
        .border_style(fg(border_c))
        .title_bottom(title_bottom.right_aligned());

    let skip = all_lines.len().saturating_sub(visible_h);
    let shown: Vec<Line<'static>> = all_lines.iter().skip(skip).cloned().collect();
    frame.render_widget(Paragraph::new(shown).block(block), area);
}

fn render_footer(frame: &mut Frame<'_>, area: Rect, view: &RenderView<'_>) {
    if let Some(toast) = view.toast {
        frame.render_widget(
            Paragraph::new(Line::from(Span::styled(format!(" {toast}"), fg(YELLOW)))),
            area,
        );
        return;
    }
    let mut spans = Vec::new();
    let hints: &[(&str, &str)] = if view.focus == Focus::Chat {
        &[
            ("Up/Down", "select"),
            ("Enter", "fold"),
            ("Ctrl+O", "expand all"),
            ("Tab", "prompt"),
            ("Shift+Tab", "mode"),
            ("Ctrl+.", "shortcuts"),
        ]
    } else {
        &[
            ("Enter", if view.busy { "queue" } else { "send" }),
            ("/", "commands"),
            ("Shift+Tab", "mode"),
            ("Ctrl+O", "blocks"),
            ("Tab", "chat"),
            ("Ctrl+\\", "dashboard"),
            ("Ctrl+.", "shortcuts"),
        ]
    };
    for (i, (k, d)) in hints.iter().enumerate() {
        if i > 0 {
            spans.push(Span::styled(" │ ", fg(GUTTER)));
        }
        spans.push(Span::styled((*k).to_string(), fg(FG_DARK)));
        spans.push(Span::styled(format!(":{d}"), fg(COMMENT)));
    }
    if !view.branch.is_empty() {
        spans.push(Span::styled(format!("  ⎇ {}", view.branch), fg(MAGENTA)));
    }
    frame.render_widget(Paragraph::new(Line::from(spans)), area);
}

fn render_modal(frame: &mut Frame<'_>, area: Rect, modal: &ModalKind, view: &RenderView<'_>) {
    let w = area.width.saturating_sub(4).clamp(32, 96);
    match modal {
        ModalKind::Approval(st) => {
            let mut lines: Vec<Line<'static>> = vec![
                Line::from(vec![
                    Span::styled("Permission requested", bold(YELLOW)),
                    if st.waiting > 0 {
                        Span::styled(format!(" · {} more waiting", st.waiting), fg(FG_DARK))
                    } else {
                        Span::raw("")
                    },
                ]),
                Line::from(vec![
                    Span::styled(format!("[{}] ", st.req.kind), fg(CYAN)),
                    Span::styled(cell_safe(&st.req.tool), bold(FG)),
                    Span::raw(" "),
                    Span::styled(cell_safe(&st.req.target), fg(ORANGE)),
                ]),
            ];
            if !st.req.reasons.is_empty() {
                lines.push(Line::from(Span::styled(
                    format!("reason: {}", st.req.reasons.join("; ")),
                    fg(YELLOW),
                )));
            }
            if let Some(prev) = &st.req.preview {
                lines.push(Line::default());
                for pl in prev.lines().take(8) {
                    let clean = cell_safe(pl);
                    let c = if clean.starts_with('+') {
                        GREEN
                    } else if clean.starts_with('-') {
                        RED
                    } else {
                        COMMENT
                    };
                    lines.push(Line::from(Span::styled(clean, fg(c))));
                }
            }
            lines.push(Line::default());
            if let Some(conf) = &st.confirm_always {
                lines.push(Line::from(Span::styled(
                    "Allow always for this session? y/N",
                    bold(YELLOW),
                )));
                lines.push(Line::from(Span::styled(
                    format!("{}No, go back  (n)", if !conf.yes_selected { "❯ " } else { "  " }),
                    if !conf.yes_selected { bold(TEAL) } else { fg(FG_DARK) },
                )));
                lines.push(Line::from(Span::styled(
                    format!(
                        "{}Yes, allow always for this session  (y)",
                        if conf.yes_selected { "❯ " } else { "  " }
                    ),
                    if conf.yes_selected { bold(TEAL) } else { fg(FG_DARK) },
                )));
            } else {
                let mut opts: Vec<(&str, &str)> = vec![("Allow once", "(y)")];
                if st.remember_always {
                    opts.push(("Allow always for this session", "(a)"));
                }
                opts.push(("Deny", "(n)"));
                for (idx, (lbl, key)) in opts.iter().enumerate() {
                    let sel = idx == st.selected_idx;
                    lines.push(Line::from(vec![
                        Span::styled(
                            format!("{}{}", if sel { "❯ " } else { "  " }, lbl),
                            if sel { bold(TEAL) } else { fg(FG_DARK) },
                        ),
                        Span::styled(format!("  {key}"), fg(DARK3)),
                    ]));
                }
            }
            if let Some(note) = &st.note {
                lines.push(Line::from(Span::styled(note.clone(), fg(YELLOW))));
            }
            lines.push(Line::from(Span::styled(
                st.footer_hint(view.input.is_empty()),
                fg(DARK3),
            )));

            let mh = (lines.len() as u16 + 2).min(area.height);
            let rect = Rect::new(
                area.x + area.width.saturating_sub(w) / 2,
                area.y + area.height.saturating_sub(mh),
                w,
                mh,
            );
            frame.render_widget(Clear, rect);
            let block = Block::default()
                .borders(Borders::ALL)
                .border_type(BorderType::Rounded)
                .border_style(fg(YELLOW));
            frame.render_widget(
                Paragraph::new(lines).block(block).wrap(Wrap { trim: false }),
                rect,
            );
        }
        ModalKind::Picker {
            title,
            body,
            items,
            index,
            dashboard,
        } => {
            let max_h = if *dashboard && !view.screen_minimal {
                area.height.saturating_sub(2)
            } else {
                area.height.saturating_sub(4).min(24)
            };
            let max_items = (max_h as usize).saturating_sub(6).max(3);
            let idx = (*index).min(items.len().saturating_sub(1));
            let start = idx
                .saturating_sub(max_items / 2)
                .min(items.len().saturating_sub(max_items));

            let mut lines = Vec::new();
            if let Some(b) = body {
                for l in b.lines().take(6) {
                    lines.push(Line::from(Span::styled(l.to_string(), fg(FG_DARK))));
                }
                lines.push(Line::default());
            }
            lines.push(Line::from(Span::styled(title.clone(), bold(TEAL))));
            for (i, it) in items.iter().enumerate().skip(start).take(max_items) {
                if it.group {
                    lines.push(Line::from(Span::styled(it.label.clone(), bold(TEAL))));
                    continue;
                }
                let sel = i == idx;
                lines.push(Line::from(vec![
                    Span::styled(
                        format!("{}{:<34}", if sel { "❯ " } else { "  " }, it.label),
                        if sel { bold(TEAL) } else { fg(FG_DARK) },
                    ),
                    Span::styled(it.hint.clone(), fg(COMMENT)),
                ]));
            }
            lines.push(Line::from(Span::styled(
                "Up/Down · PgUp/PgDn · Enter select · Esc close",
                fg(DARK3),
            )));

            let mw = if *dashboard && !view.screen_minimal {
                area.width.saturating_sub(2)
            } else {
                w
            };
            let mh = (lines.len() as u16 + 2).min(max_h);
            let rect = Rect::new(
                area.x + area.width.saturating_sub(mw) / 2,
                area.y + area.height.saturating_sub(mh) / 2,
                mw,
                mh,
            );
            frame.render_widget(Clear, rect);
            let block = Block::default()
                .borders(Borders::ALL)
                .border_type(BorderType::Rounded)
                .border_style(fg(PROMPT_BORDER_ACTIVE));
            frame.render_widget(Paragraph::new(lines).block(block), rect);
        }
        ModalKind::Input {
            title,
            body,
            hint,
            value,
            secret,
            error,
            busy,
        } => {
            let shown = if *secret {
                "•".repeat(value.chars().count().min(48))
            } else {
                value.clone()
            };
            let mut lines = vec![Line::from(Span::styled(title.clone(), bold(TEAL)))];
            for b in body {
                lines.push(Line::from(Span::styled(b.clone(), fg(FG_DARK))));
            }
            if !body.is_empty() {
                lines.push(Line::default());
            }
            lines.push(Line::from(vec![
                Span::styled("› ", fg(TEAL)),
                Span::styled(shown, fg(FG)),
                Span::styled(" ", Style::default().bg(FG_DARK)),
            ]));
            if let Some(err) = error {
                lines.push(Line::from(Span::styled(err.clone(), fg(RED))));
            }
            lines.push(Line::from(Span::styled(
                hint.clone(),
                fg(if *busy { MAGENTA } else { DARK3 }),
            )));
            if !*busy {
                lines.push(Line::from(Span::styled("Enter submit · Esc cancel", fg(DARK3))));
            }

            let mh = (lines.len() as u16 + 2).min(area.height.saturating_sub(4));
            let rect = Rect::new(
                area.x + area.width.saturating_sub(w) / 2,
                area.y + area.height.saturating_sub(mh) / 2,
                w,
                mh,
            );
            frame.render_widget(Clear, rect);
            let block = Block::default()
                .borders(Borders::ALL)
                .border_type(BorderType::Rounded)
                .border_style(fg(TEAL));
            frame.render_widget(
                Paragraph::new(lines).block(block).wrap(Wrap { trim: false }),
                rect,
            );
        }
        ModalKind::Text {
            title,
            lines,
            offset,
        } => {
            let mw = area.width.saturating_sub(4).clamp(40, 108);
            let mh = area.height.saturating_sub(3).max(8);
            let inner_h = (mh as usize).saturating_sub(4).max(1);
            let max_off = lines.len().saturating_sub(inner_h);
            let off = (*offset).min(max_off);

            let mut shown = vec![Line::from(Span::styled(title.clone(), bold(TEAL)))];
            shown.extend(lines.iter().skip(off).take(inner_h).cloned());
            shown.push(Line::from(Span::styled(
                if lines.len() > inner_h {
                    "Up/Down PgUp/PgDn wheel scroll · Esc/q close"
                } else {
                    "Esc/q close"
                },
                fg(DARK3),
            )));

            let rect = Rect::new(
                area.x + area.width.saturating_sub(mw) / 2,
                area.y + area.height.saturating_sub(mh) / 2,
                mw,
                mh,
            );
            frame.render_widget(Clear, rect);
            let block = Block::default()
                .borders(Borders::ALL)
                .border_type(BorderType::Rounded)
                .border_style(fg(GUTTER));
            frame.render_widget(Paragraph::new(shown).block(block), rect);
        }
    }
}

pub fn build_dropdown_rows(
    input: &str,
    cfg: &BsConfig,
) -> Vec<DropdownRow> {
    if let Some(q) = crate::tui::commands::model_search_query(input) {
        let ql = q.to_ascii_lowercase();
        let mut out = Vec::new();
        let mut providers = vec![cfg.provider.clone()];
        for p in std::iter::once("openrouter".to_string()).chain(cfg.providers.keys().cloned()) {
            if !providers.contains(&p) {
                providers.push(p);
            }
        }
        for p in providers {
            for m in crate::models::models_for(&p, cfg) {
                if ql.is_empty()
                    || m.id.to_ascii_lowercase().contains(&ql)
                    || p.to_ascii_lowercase().contains(&ql)
                {
                    out.push(DropdownRow {
                        left: p.clone(),
                        right: m.id,
                    });
                }
            }
        }
        return out;
    }
    if let Some(q) = crate::tui::commands::effort_search_query(input) {
        let ql = q.to_ascii_lowercase();
        let mut levels = vec!["".to_string()];
        levels.extend(crate::models::reasoning_for(&cfg.provider, &cfg.model, cfg).levels);
        return levels
            .into_iter()
            .filter(|e| ql.is_empty() || effort_label(e).to_ascii_lowercase().contains(&ql))
            .map(|e| DropdownRow {
                left: effort_label(&e).to_string(),
                right: format!("effort for {}", cfg.model),
            })
            .collect();
    }
    match_commands(input)
        .into_iter()
        .map(|c| DropdownRow {
            left: c.name.to_string(),
            right: c.desc.to_string(),
        })
        .collect()
}

pub fn format_help_lines() -> Vec<Line<'static>> {
    let mut lines = vec![Line::from(Span::styled("Commands", bold(TEAL)))];
    for c in COMMANDS {
        lines.push(Line::from(vec![
            Span::styled(format!("  {:<18}", c.name), fg(YELLOW)),
            Span::styled(c.desc, fg(FG_DARK)),
        ]));
    }
    lines.push(Line::default());
    lines.push(Line::from(Span::styled("Shortcuts", bold(TEAL))));
    for b in crate::tui::keymap::KEYMAP {
        lines.push(Line::from(vec![
            Span::styled(format!("  {:<22}", b.keys), fg(CYAN)),
            Span::styled(b.action, fg(FG_DARK)),
        ]));
    }
    lines
}

#[cfg(test)]
mod tests {
    use super::*;
    use ratatui::Terminal;
    use ratatui::backend::TestBackend;

    #[test]
    fn test_backend_renders_logo_status_bar_and_prompt_box() {
        let backend = TestBackend::new(100, 30);
        let mut term = Terminal::new(backend).unwrap();
        let cfg = BsConfig::default();
        let stats = LiveStats {
            ttft_ms: Some(120.0),
            tok_per_sec: Some(45.0),
            cache_pct: Some(80),
            prompt_tokens: Some(1500),
            completion_tokens: Some(300),
            ..Default::default()
        };
        let entries = Vec::new();
        let expanded = BTreeSet::new();
        let dropdown = build_dropdown_rows("/mo", &cfg);
        let view = RenderView {
            cfg: &cfg,
            cwd_display: "~/repo",
            branch: "main",
            transport_label: "peerd-tls",
            session_id: "sess-1",
            stats: &stats,
            total_prompt_tokens: 1500,
            total_completion_tokens: 300,
            busy: false,
            turn_elapsed_ms: 0,
            tick: 0,
            ascii: false,
            screen_minimal: false,
            focus: Focus::Prompt,
            entries: &entries,
            expanded: &expanded,
            expand_all: false,
            selected_block: None,
            scroll_from_bottom: 0,
            input: "/mo",
            cursor: 3,
            attachments_label: None,
            queued: &[],
            queue_idx: -1,
            dropdown: &dropdown,
            dropdown_idx: 0,
            modal: None,
            toast: None,
            dash_sessions: &[],
        };

        term.draw(|f| {
            render_ui(f, &view);
        })
        .unwrap();

        let buf = term.backend().buffer();
        let mut full = String::new();
        for y in 0..buf.area.height {
            for x in 0..buf.area.width {
                full.push_str(buf[(x, y)].symbol());
            }
            full.push('\n');
        }
        assert!(full.contains("BS v2.0.0"), "missing status bar version:\n{full}");
        assert!(full.contains("[peerd-tls]"), "missing transport badge:\n{full}");
        assert!(full.contains("TTFT 120ms"), "missing TTFT:\n{full}");
        assert!(full.contains("45 tok/s"), "missing tok/s:\n{full}");
        assert!(full.contains("cache 80%"), "missing cache %:\n{full}");
        assert!(full.contains("ASK"), "missing mode pill:\n{full}");
        assert!(full.contains(LOGO[0]), "missing LOGO:\n{full}");
        assert!(full.contains("❯ /mo"), "missing prompt box:\n{full}");
        assert!(full.contains("/model"), "missing slash dropdown:\n{full}");
    }

    #[test]
    fn test_backend_renders_ascii_logo_when_enabled() {
        let backend = TestBackend::new(90, 26);
        let mut term = Terminal::new(backend).unwrap();
        let cfg = BsConfig::default();
        let stats = LiveStats::default();
        let entries = Vec::new();
        let expanded = BTreeSet::new();
        let view = RenderView {
            cfg: &cfg,
            cwd_display: "~/repo",
            branch: "",
            transport_label: "direct",
            session_id: "",
            stats: &stats,
            total_prompt_tokens: 0,
            total_completion_tokens: 0,
            busy: false,
            turn_elapsed_ms: 0,
            tick: 0,
            ascii: true,
            screen_minimal: false,
            focus: Focus::Prompt,
            entries: &entries,
            expanded: &expanded,
            expand_all: false,
            selected_block: None,
            scroll_from_bottom: 0,
            input: "",
            cursor: 0,
            attachments_label: None,
            queued: &[],
            queue_idx: -1,
            dropdown: &[],
            dropdown_idx: 0,
            modal: None,
            toast: None,
            dash_sessions: &[],
        };
        term.draw(|f| {
            render_ui(f, &view);
        })
        .unwrap();
        let buf = term.backend().buffer();
        let mut full = String::new();
        for y in 0..buf.area.height {
            for x in 0..buf.area.width {
                full.push_str(buf[(x, y)].symbol());
            }
            full.push('\n');
        }
        assert!(full.contains(LOGO_ASCII[0].trim()));
    }

    #[test]
    fn test_backend_renders_chat_viewport_and_approval_modal() {
        use crate::tools::ApprovalRequest;
        use std::time::Instant;

        let backend = TestBackend::new(100, 30);
        let mut term = Terminal::new(backend).unwrap();
        let cfg = BsConfig::default();
        let stats = LiveStats::default();
        let entries = vec![
            Entry::User {
                text: "inspect main.rs".into(),
            },
            Entry::Thought {
                text: "checking imports".into(),
                open: false,
            },
            Entry::Tool {
                id: "c1".into(),
                name: "read".into(),
                summary: "src/main.rs".into(),
                running: false,
                ok: true,
                output: "+fn main() {}\n-fn old() {}".into(),
            },
            Entry::Assistant {
                text: "Done!\n```rust\nfn main() {}\n```".into(),
                open: false,
            },
        ];
        let expanded = BTreeSet::new();
        let approval = ModalKind::Approval(ApprovalDialogState::new(
            ApprovalRequest {
                tool: "bash".into(),
                kind: "shell".into(),
                target: "cargo test".into(),
                preview: Some("+cargo test".into()),
                reasons: vec!["executes shell command".into()],
            },
            true,
            "allow",
            0,
            Instant::now(),
        ));
        let view = RenderView {
            cfg: &cfg,
            cwd_display: "~/repo",
            branch: "main",
            transport_label: "ssh",
            session_id: "s1",
            stats: &stats,
            total_prompt_tokens: 100,
            total_completion_tokens: 50,
            busy: true,
            turn_elapsed_ms: 1200,
            tick: 2,
            ascii: false,
            screen_minimal: false,
            focus: Focus::Prompt,
            entries: &entries,
            expanded: &expanded,
            expand_all: false,
            selected_block: None,
            scroll_from_bottom: 0,
            input: "",
            cursor: 0,
            attachments_label: None,
            queued: &[],
            queue_idx: -1,
            dropdown: &[],
            dropdown_idx: 0,
            modal: Some(&approval),
            toast: None,
            dash_sessions: &[],
        };
        term.draw(|f| {
            render_ui(f, &view);
        })
        .unwrap();

        let buf = term.backend().buffer();
        let mut full = String::new();
        for y in 0..buf.area.height {
            for x in 0..buf.area.width {
                full.push_str(buf[(x, y)].symbol());
            }
            full.push('\n');
        }
        assert!(full.contains("Permission requested"));
        assert!(full.contains("Allow once"));
        assert!(full.contains("Allow always for this session"));
        assert!(full.contains("Working 1.2s"));
        assert!(full.contains("[ssh]"));
    }
}
