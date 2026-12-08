use std::path::Path;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct SlashCommandDef {
    pub name: &'static str,
    pub desc: &'static str,
}

pub const COMMANDS: &[SlashCommandDef] = &[
    SlashCommandDef { name: "/help", desc: "commands and keys" },
    SlashCommandDef { name: "/changelog", desc: "what changed in each version" },
    SlashCommandDef { name: "/plan", desc: "plan mode (read-only); /plan <task> plans it" },
    SlashCommandDef { name: "/ask", desc: "ask mode: asks (y/a/n) before edits & commands (alias /default)" },
    SlashCommandDef { name: "/auto", desc: "toggle auto mode (workspace-write, auto-approve)" },
    SlashCommandDef { name: "/dont-ask", desc: "dont-ask mode: anything that would ask is declined" },
    SlashCommandDef { name: "/always-approve", desc: "toggle always-approve (no sandbox, no approvals)" },
    SlashCommandDef { name: "/model", desc: "choose the model (saved as default; --session: this session only)" },
    SlashCommandDef { name: "/provider", desc: "switch provider, or add one" },
    SlashCommandDef { name: "/mode", desc: "pick or set the permission mode (/mode plan, /mode ask, ...)" },
    SlashCommandDef { name: "/effort", desc: "reasoning effort for the current model (--session: this session only)" },
    SlashCommandDef { name: "/variant", desc: "OpenRouter routing for paid models: /variant nitro|floor|exacto|off" },
    SlashCommandDef { name: "/fallback", desc: "models tried on 429/unavailable: /fallback a,b | none | default" },
    SlashCommandDef { name: "/subagents", desc: "subagent models: /subagents inherit | <model> | options ..." },
    SlashCommandDef { name: "/subagent-effort", desc: "subagent effort: /subagent-effort inherit | <level> | options ..." },
    SlashCommandDef { name: "/max-agents", desc: "most agents at once counting main: /max-agents <n> | off" },
    SlashCommandDef { name: "/resume", desc: "resume a saved session in this folder" },
    SlashCommandDef { name: "/new", desc: "start a fresh session" },
    SlashCommandDef { name: "/compact", desc: "summarize the conversation to free context" },
    SlashCommandDef { name: "/context", desc: "context window use, sandbox and network state" },
    SlashCommandDef { name: "/copy", desc: "copy an answer: /copy [N] [file]" },
    SlashCommandDef { name: "/export", desc: "save the transcript as markdown: /export [file]" },
    SlashCommandDef { name: "/history", desc: "prompts sent in this session" },
    SlashCommandDef { name: "/recap", desc: "ask the agent for a recap of the session" },
    SlashCommandDef { name: "/rename", desc: "rename this session: /rename <title>" },
    SlashCommandDef { name: "/delete", desc: "delete this session and start fresh" },
    SlashCommandDef { name: "/session-info", desc: "id, file, model, mode and usage of this session" },
    SlashCommandDef { name: "/usage", desc: "token usage per turn" },
    SlashCommandDef { name: "/view-plan", desc: "show the current plan" },
    SlashCommandDef { name: "/settings", desc: "settings: keys, provider, model, mode, sandbox, network" },
    SlashCommandDef { name: "/login", desc: "add or replace your API key" },
    SlashCommandDef { name: "/logout", desc: "remove a saved API key" },
    SlashCommandDef { name: "/mcps", desc: "configured MCP servers" },
    SlashCommandDef { name: "/peers", desc: "list and probe configured remote peers" },
    SlashCommandDef { name: "/sync", desc: "sync DSH/BS sessions with peers: /sync [peer] [--pull|--push] [--cwd]" },
    SlashCommandDef { name: "/doctor", desc: "sandbox, network and key checks for this session" },
    SlashCommandDef { name: "/release-notes", desc: "what changed in this version" },
    SlashCommandDef { name: "/image", desc: "attach an image: /image <path>, or paste | clear" },
    SlashCommandDef { name: "/skills", desc: "bundled, user, and project skills" },
    SlashCommandDef { name: "/transcript", desc: "the whole conversation in a scrollable viewer" },
    SlashCommandDef { name: "/find", desc: "search the conversation: /find <text>" },
    SlashCommandDef { name: "/queue", desc: "prompts queued behind the running turn" },
    SlashCommandDef { name: "/privacy", desc: "what leaves this computer, and where it goes" },
    SlashCommandDef { name: "/docs", desc: "bundled docs: /docs [readme|commands|security|changelog|credits]" },
    SlashCommandDef { name: "/tutorial", desc: "quick tips" },
    SlashCommandDef { name: "/shortcuts", desc: "every key and mouse action (Ctrl+.)" },
    SlashCommandDef { name: "/dashboard", desc: "full-screen agent & session dashboard (Ctrl+\\)" },
    SlashCommandDef { name: "/fullscreen", desc: "agent list fills the screen" },
    SlashCommandDef { name: "/minimal", desc: "agent list as a short panel" },
    SlashCommandDef { name: "/rewind", desc: "leave this chat for a fresh one; the saved log stays" },
    SlashCommandDef { name: "/mouse", desc: "turn mouse capture on / off" },
    SlashCommandDef { name: "/quit", desc: "exit" },
];

pub const HIDDEN_COMMANDS: &[&str] = &["/about", "/thinking", "/update"];

pub fn canonical_command(raw: &str) -> &str {
    match raw {
        "/?" => "/help",
        "/m" | "-m" | "/models" => "/model",
        "/clear" | "/home" | "/welcome" | "/fork" => "/new",
        "/exit" | "/q" => "/quit",
        "/config" | "/prefs" | "/preferences" | "/keys" => "/settings",
        "/cost" => "/usage",
        "/title" => "/rename",
        "/summarize" | "/memory" | "/remember" => "/recap",
        "/changelog" => "/release-notes",
        "/credits" => "/about",
        "/providers" => "/provider",
        "/img" => "/image",
        "/yolo" => "/always-approve",
        "/default" | "/normal" => "/ask",
        "/dontask" => "/dont-ask",
        "/mcp" => "/mcps",
        "/info" | "/status" => "/session-info",
        "/log" => "/transcript",
        "/howto" | "/guides" => "/docs",
        "/tour" | "/onboarding" => "/tutorial",
        "/show-plan" | "/plan-view" => "/view-plan",
        "/terminal-setup" | "/terminal-check" | "/terminal-info" | "/hooks" => "/doctor",
        "/fallbacks" => "/fallback",
        "/subagent" | "/subagent-model" => "/subagents",
        "/subeffort" => "/subagent-effort",
        "/maxagents" | "/concurrency" | "/parallel" | "/parallel-agents" => "/max-agents",
        "/agents-dashboard" | "/sessions" => "/dashboard",
        "/keys-help" | "/keybindings" => "/shortcuts",
        "/undo" => "/rewind",
        "/plugins" | "/marketplace" => "/skills",
        _ => raw,
    }
}

pub fn is_exact_command(raw: &str) -> bool {
    let trimmed = raw.trim();
    COMMANDS.iter().any(|c| c.name == trimmed)
        || HIDDEN_COMMANDS.contains(&trimmed)
        || canonical_command(trimmed) != trimmed
}

pub fn match_commands(input: &str) -> Vec<&'static SlashCommandDef> {
    let trimmed = input.trim_start();
    if !trimmed.starts_with('/') {
        return Vec::new();
    }
    let prefix = trimmed.split_whitespace().next().unwrap_or("");
    if trimmed.contains(' ') {
        return Vec::new();
    }
    let p_lower = prefix.to_ascii_lowercase();
    let mut exact = Vec::new();
    let mut starts = Vec::new();
    let mut contains = Vec::new();
    for cmd in COMMANDS {
        if cmd.name == p_lower {
            exact.push(cmd);
        } else if cmd.name.starts_with(&p_lower) {
            starts.push(cmd);
        } else if p_lower.len() > 1 && (cmd.name.contains(&p_lower[1..]) || cmd.desc.to_ascii_lowercase().contains(&p_lower[1..])) {
            contains.push(cmd);
        }
    }
    exact.extend(starts);
    exact.extend(contains);
    exact
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ParsedSlash {
    pub raw: String,
    pub canonical: String,
    pub arg: String,
}

pub fn parse_slash_line(line: &str) -> Option<ParsedSlash> {
    let t = line.trim();
    if !t.starts_with('/') && !t.starts_with("-m ") && t != "-m" {
        return None;
    }
    let mut parts = t.splitn(2, char::is_whitespace);
    let raw = parts.next()?.trim().to_string();
    let arg = parts.next().unwrap_or("").trim().to_string();
    let canonical = canonical_command(&raw).to_string();
    Some(ParsedSlash { raw, canonical, arg })
}

pub fn strip_flag(arg: &str, flag: &str) -> (String, bool) {
    let mut found = false;
    let mut kept = Vec::new();
    for tok in arg.split_whitespace() {
        if tok == flag {
            found = true;
        } else {
            kept.push(tok);
        }
    }
    (kept.join(" "), found)
}

pub fn model_search_query(input: &str) -> Option<&str> {
    let trimmed = input.trim_start();
    if let Some(rest) = trimmed.strip_prefix("/model") {
        if rest.is_empty() {
            return Some("");
        }
        if let Some(after) = rest.strip_prefix(char::is_whitespace) {
            return Some(after.trim_start());
        }
    }
    if let Some(rest) = trimmed.strip_prefix("/m") {
        if rest.is_empty() {
            return Some("");
        }
        if let Some(after) = rest.strip_prefix(char::is_whitespace) {
            return Some(after.trim_start());
        }
    }
    None
}

pub fn effort_search_query(input: &str) -> Option<&str> {
    let trimmed = input.trim_start();
    let rest = trimmed.strip_prefix("/effort")?;
    if rest.is_empty() {
        return Some("");
    }
    rest.strip_prefix(char::is_whitespace).map(|s| s.trim_start())
}

pub fn is_image_ext(path: &str) -> bool {
    let low = path.trim().trim_matches('"').trim_matches('\'').to_ascii_lowercase();
    [".png", ".jpg", ".jpeg", ".webp", ".gif"]
        .iter()
        .any(|ext| low.ends_with(ext))
}

pub fn clean_path_token(raw: &str, cwd: &Path) -> std::path::PathBuf {
    let mut p = raw.trim();
    if (p.starts_with('\'') && p.ends_with('\'')) || (p.starts_with('"') && p.ends_with('"')) {
        if p.len() >= 2 {
            p = &p[1..p.len() - 1];
        }
    }
    let p = p.strip_prefix("file://").unwrap_or(p);
    let unescaped = p.replace("\\ ", " ");
    let expanded = if unescaped == "~" {
        dirs::home_dir().unwrap_or_else(|| cwd.to_path_buf())
    } else if let Some(rest) = unescaped.strip_prefix("~/") {
        dirs::home_dir()
            .unwrap_or_else(|| cwd.to_path_buf())
            .join(rest)
    } else {
        std::path::PathBuf::from(&unescaped)
    };
    if expanded.is_absolute() {
        expanded
    } else {
        cwd.join(expanded)
    }
}

/// Extract `@image.png` tokens from prompt text when they refer to existing image files.
/// Non-image `@file.rs` tokens are left untouched in the prompt text.
pub fn extract_image_refs(text: &str, cwd: &Path) -> (String, Vec<std::path::PathBuf>) {
    let mut images = Vec::new();
    let mut out = String::with_capacity(text.len());
    let mut chars = text.char_indices().peekable();
    while let Some((idx, ch)) = chars.next() {
        if ch == '@' && (idx == 0 || text[..idx].ends_with(char::is_whitespace)) {
            let start = idx + 1;
            let mut end = start;
            let mut quote = None;
            if let Some(&(_, q)) = chars.peek() {
                if q == '"' || q == '\'' {
                    quote = Some(q);
                    chars.next();
                }
            }
            if let Some(q) = quote {
                while let Some((i, c)) = chars.next() {
                    end = i + c.len_utf8();
                    if c == q {
                        break;
                    }
                }
            } else {
                while let Some(&(i, c)) = chars.peek() {
                    if c.is_whitespace() {
                        break;
                    }
                    end = i + c.len_utf8();
                    chars.next();
                }
            }
            let tok = &text[start..end];
            let cand = clean_path_token(tok, cwd);
            if is_image_ext(&cand.to_string_lossy()) && cand.is_file() {
                images.push(cand);
                continue;
            }
            out.push('@');
            out.push_str(tok);
        } else {
            out.push(ch);
        }
    }
    let normalized = out
        .split(' ')
        .filter(|s| !s.is_empty())
        .collect::<Vec<_>>()
        .join(" ");
    (normalized, images)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs;

    #[test]
    fn all_commands_and_aliases_resolve() {
        let required = [
            "/help", "/?", "/plan", "/ask", "/default", "/normal", "/auto", "/dont-ask",
            "/dontask", "/always-approve", "/yolo", "/mode", "/model", "/m", "-m", "/models",
            "/provider", "/providers", "/effort", "/variant", "/fallback", "/subagents",
            "/subagent-effort", "/max-agents", "/maxagents", "/concurrency", "/parallel",
            "/resume", "/new", "/clear", "/home", "/welcome", "/compact", "/context", "/copy",
            "/export", "/history", "/recap", "/summarize", "/rename", "/title", "/delete",
            "/session-info", "/info", "/usage", "/cost", "/view-plan", "/show-plan",
            "/plan-view", "/settings", "/config", "/preferences", "/prefs", "/login", "/logout",
            "/mcps", "/mcp", "/peers", "/sync", "/doctor", "/release-notes", "/changelog",
            "/image", "/img", "/skills", "/transcript", "/log", "/find", "/queue", "/privacy",
            "/docs", "/tutorial", "/shortcuts", "/keybindings", "/keys-help", "/dashboard",
            "/agents-dashboard", "/fullscreen", "/minimal", "/rewind", "/mouse", "/quit",
            "/exit", "/q",
        ];
        for raw in required {
            let parsed = parse_slash_line(raw).unwrap_or_else(|| panic!("failed to parse {raw}"));
            let canon = parsed.canonical;
            let known = COMMANDS.iter().any(|c| c.name == canon)
                || HIDDEN_COMMANDS.contains(&canon.as_str());
            assert!(known, "{raw} -> {canon} is not a known canonical command");
        }
    }

    #[test]
    fn autocomplete_matches_prefix_and_exact() {
        let m = match_commands("/mo");
        assert!(m.iter().any(|c| c.name == "/model"));
        assert!(m.iter().any(|c| c.name == "/mode"));
        assert!(m.iter().any(|c| c.name == "/mouse"));

        let exact = match_commands("/plan");
        assert_eq!(exact[0].name, "/plan");
        assert!(is_exact_command("/plan"));
        assert!(is_exact_command("/?"));
        assert!(!is_exact_command("/pla"));
        assert!(match_commands("/plan do something").is_empty());
    }

    #[test]
    fn strip_session_and_project_flags() {
        let (a, s) = strip_flag("high --session", "--session");
        assert!(s);
        assert_eq!(a, "high");

        let (a2, p) = strip_flag("--project nitro", "--project");
        assert!(p);
        assert_eq!(a2, "nitro");
    }

    #[test]
    fn extract_image_refs_keeps_code_refs_and_pulls_existing_images() {
        let dir = std::env::temp_dir().join(format!("bs-tui-img-test-{}", std::process::id()));
        let _ = fs::create_dir_all(&dir);
        let img = dir.join("shot.png");
        fs::write(&img, b"fake").unwrap();
        let (txt, found) = extract_image_refs("check @shot.png and @src/main.rs", &dir);
        assert_eq!(found, vec![img.clone()]);
        assert_eq!(txt, "check and @src/main.rs");
        let _ = fs::remove_dir_all(&dir);
    }
}
