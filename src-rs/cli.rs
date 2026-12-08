use crate::agent::{AgentEvent, AgentSession, ImageAttachment, load_image_attachment};
use crate::brand::{COMMAND, CHANGELOG_MD, COMMANDS_MD, CREDITS_MD, NAME, README_MD, SECURITY_MD, VERSION};
use crate::config::{
    BsConfig, PeerConfig, ProviderConfig, SshTunnelConfig, all_keys, apply_setting, effective_config,
    get_key, get_mode, load_config, paths, provider_needs_key, remove_key, resolve_effort, resolve_sandbox,
    save_config, save_key, setting_value, settings_view, unset_setting,
};
use crate::models::{curated_deepseek, curated_free, fetch_openrouter_models, reasoning_for, split_target};
use crate::peerd::{DEFAULT_PEERD_PORT, ensure_server_credentials, install_daemon_service, run_peerd};
use crate::peers::{
    import_from_peer, pair_peerd, probe_peer, pull_session_from_peers, reanchor_if_missing_cwd,
    sync_sessions_with_peer, valid_peer_name, valid_ssh_host, SyncOptions,
};
use crate::providers::preset;
use crate::reasoning::describe_spec;
use crate::sandbox::hidden_paths;
use crate::sessions::{delete_session, disk_usage, export_session, find_session, list_sessions, rename_session, search_sessions, usage_summary};
use crate::tools::{ApprovalDecision, ApprovalRequest, list_skills};
use crate::tui::{TuiOpts, run_tui};
use crate::update::{UpdateOptions, run_update};
use crate::worktree::{create_worktree, gc_worktrees, list_worktrees, remove_worktree};
use serde_json::{Value, json};
use std::collections::BTreeMap;
use std::env;
use std::fs::{OpenOptions, read_to_string};
use std::io::Write;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use tokio::sync::mpsc;

const SUBCOMMANDS: &[&str] = &[
    "config", "completions", "doctor", "du", "export", "inspect", "login", "logout", "mcp",
    "models", "peerd", "peers", "providers", "sessions", "sync", "update", "usage", "version",
    "worktree",
];

fn die(msg: &str) -> ! {
    eprintln!("{COMMAND}: {msg}");
    std::process::exit(1);
}

#[derive(Default)]
struct ParsedArgs {
    pos: Vec<String>,
    flags: BTreeMap<String, String>,
    bools: BTreeMap<String, bool>,
    multi: BTreeMap<String, Vec<String>>,
}

fn parse_args(raw: &[String]) -> ParsedArgs {
    let mut out = ParsedArgs::default();
    let multi_keys = ["allow", "deny", "image", "env", "header"];
    let bool_keys = [
        "print", "single", "always-approve", "yolo", "dangerously-skip-permissions",
        "tool-network", "allow-declines", "no-plan", "disable-web-search", "no-alt-screen",
        "no-mouse", "no-auto-update", "agents-skills", "continue", "version", "help",
        "json", "all", "live", "vision", "check", "credits", "force", "dry-run",
        "project", "import-env", "status", "local", "api", "with-key", "with-keys",
        "auto-sync", "import", "pull", "push", "include-tmp", "alpha", "stable", "verify",
        "prerelease", "ascii", "cwd-filter", "no-key",
    ];
    let aliases: BTreeMap<&str, &str> = BTreeMap::from([
        ("m", "model"), ("p", "print"), ("r", "resume"), ("c", "continue"), ("w", "worktree"),
        ("v", "version"), ("h", "help"), ("i", "image"), ("C", "cwd"), ("n", "limit"),
        ("f", "force"), ("y", "yes"), ("e", "effort"), ("o", "output"),
    ]);

    let first_non_flag = raw.first().map(|s| s.as_str()).unwrap_or("");
    let is_sync_or_peers = matches!(first_non_flag, "sync" | "peers");

    let mut i = 0;
    let mut after_dd = false;
    while i < raw.len() {
        let a = &raw[i];
        if !after_dd && a == "--" {
            after_dd = true;
            i += 1;
            continue;
        }
        if !after_dd && a.starts_with("--") {
            let body = &a[2..];
            let (raw_k, eq_val) = match body.split_once('=') {
                Some((k, v)) => (k, Some(v.to_string())),
                None => (body, None),
            };
            let k = if raw_k == "with-keys" { "with-key" } else { raw_k };
            if multi_keys.contains(&k) {
                let val = eq_val.unwrap_or_else(|| {
                    i += 1;
                    raw.get(i).cloned().unwrap_or_default()
                });
                out.multi.entry(k.to_string()).or_default().push(val);
            } else if bool_keys.contains(&k) || (is_sync_or_peers && k == "cwd") {
                let b = eq_val.as_deref().map(|v| v != "false" && v != "0").unwrap_or(true);
                out.bools.insert(k.to_string(), b);
            } else if k == "resume" || k == "worktree" {
                if let Some(v) = eq_val {
                    out.flags.insert(k.to_string(), v);
                } else if raw.get(i + 1).is_some_and(|n| !n.starts_with('-')) {
                    i += 1;
                    out.flags.insert(k.to_string(), raw[i].clone());
                } else {
                    out.bools.insert(k.to_string(), true);
                }
            } else {
                let val = eq_val.unwrap_or_else(|| {
                    i += 1;
                    raw.get(i).cloned().unwrap_or_default()
                });
                out.flags.insert(k.to_string(), val);
            }
            i += 1;
            continue;
        }
        if !after_dd && a.starts_with('-') && a.len() >= 2 {
            let short = &a[1..2];
            let mapped = aliases.get(short).copied().unwrap_or(short);
            let inline = if a.len() > 2 { Some(a[2..].to_string()) } else { None };
            if multi_keys.contains(&mapped) {
                let val = inline.unwrap_or_else(|| {
                    i += 1;
                    raw.get(i).cloned().unwrap_or_default()
                });
                out.multi.entry(mapped.to_string()).or_default().push(val);
            } else if bool_keys.contains(&mapped) {
                out.bools.insert(mapped.to_string(), true);
            } else if mapped == "resume" || mapped == "worktree" {
                if let Some(v) = inline {
                    out.flags.insert(mapped.to_string(), v);
                } else if raw.get(i + 1).is_some_and(|n| !n.starts_with('-')) {
                    i += 1;
                    out.flags.insert(mapped.to_string(), raw[i].clone());
                } else {
                    out.bools.insert(mapped.to_string(), true);
                }
            } else {
                let val = inline.unwrap_or_else(|| {
                    i += 1;
                    raw.get(i).cloned().unwrap_or_default()
                });
                out.flags.insert(mapped.to_string(), val);
            }
            i += 1;
            continue;
        }
        out.pos.push(a.clone());
        i += 1;
    }
    out
}

fn flag_str<'a>(p: &'a ParsedArgs, k: &str) -> Option<&'a str> {
    p.flags.get(k).map(String::as_str)
}

fn flag_bool(p: &ParsedArgs, k: &str) -> bool {
    p.bools.get(k).copied().unwrap_or(false)
}

fn print_help() {
    println!("{NAME} v{VERSION} — native terminal coding agent\n");
    println!("{COMMANDS_MD}");
}

fn apply_runtime_flags(cfg: &mut BsConfig, p: &ParsedArgs) {
    if let Some(m) = flag_str(p, "provider") {
        cfg.provider = m.to_string();
    }
    if let Some(m) = flag_str(p, "model") {
        let t = split_target(m, cfg);
        cfg.provider = t.provider;
        cfg.model = t.model;
    }
    if let Some(eff) = flag_str(p, "reasoning-effort").or_else(|| flag_str(p, "effort")) {
        cfg.effort = resolve_effort(eff);
    }
    if let Some(var) = flag_str(p, "variant") {
        cfg.model_variant = if var == "off" { String::new() } else { var.to_string() };
    }
    if let Some(hm) = flag_str(p, "harness-mode") {
        if hm == "ptc" || hm == "standard" {
            cfg.harness_mode = hm.to_string();
        } else {
            die("--harness-mode must be ptc or standard");
        }
    }
    if let Some(tm) = flag_str(p, "team") {
        cfg.team = tm != "off" && tm != "false" && tm != "0";
    }
    if let Some(ma) = flag_str(p, "max-agents") {
        if let Ok(n) = ma.parse::<usize>() {
            cfg.max_agents = n;
        }
    }
    if let Some(pm) = flag_str(p, "permission-mode") {
        if let Some(canon) = crate::config::resolve_mode_id(pm) {
            cfg.mode = canon.to_string();
        } else {
            die(&format!("unknown permission mode {pm}"));
        }
    }
    if flag_bool(p, "always-approve") || flag_bool(p, "yolo") || flag_bool(p, "dangerously-skip-permissions") {
        cfg.mode = "always-approve".to_string();
    }
    if let Some(sb) = flag_str(p, "sandbox") {
        if let Some(s) = resolve_sandbox(sb) {
            cfg.sandbox = s.to_string();
        } else {
            die(&format!("unknown sandbox {sb}"));
        }
    }
    if flag_bool(p, "tool-network") {
        cfg.tool_network = true;
    }
    if flag_bool(p, "agents-skills") {
        cfg.agents_skills = true;
    }
    if flag_bool(p, "disable-web-search") {
        cfg.web_tools = Some(false);
    }
    if let Some(rules) = flag_str(p, "rules").or_else(|| flag_str(p, "append-system-prompt")) {
        if !rules.is_empty() {
            if !cfg.rules.is_empty() {
                cfg.rules.push('\n');
            }
            cfg.rules.push_str(rules);
        }
    }
    if let Some(a) = p.multi.get("allow") {
        cfg.permissions.allow.extend(a.iter().cloned());
    }
    if let Some(d) = p.multi.get("deny") {
        cfg.permissions.deny.extend(d.iter().cloned());
    }
}

pub async fn run_from_env() -> i32 {
    let raw: Vec<String> = env::args().skip(1).collect();
    let p = parse_args(&raw);

    if flag_bool(&p, "version") && p.pos.is_empty() {
        println!("{NAME} {VERSION}");
        return 0;
    }
    if flag_bool(&p, "help") && p.pos.is_empty() {
        print_help();
        return 0;
    }

    let cwd = flag_str(&p, "cwd")
        .map(PathBuf::from)
        .unwrap_or_else(|| env::current_dir().unwrap_or_else(|_| PathBuf::from(".")));

    if let Some(sub) = p.pos.first().map(String::as_str) {
        if SUBCOMMANDS.contains(&sub) || matches!(sub, "keys" | "credits" | "about" | "skills" | "provider" | "peerd-cred") {
            return run_subcommand(sub, &p.pos[1..], &p, &cwd).await;
        }
    }

    if !cwd.is_dir() {
        eprintln!("{COMMAND}: no such directory {}", cwd.display());
        return 1;
    }
    let explicit_always_approve = flag_bool(&p, "always-approve")
        || flag_bool(&p, "yolo")
        || flag_bool(&p, "dangerously-skip-permissions")
        || flag_str(&p, "permission-mode")
            .is_some_and(|pm| crate::config::resolve_mode_id(pm) == Some("always-approve"));
    let mut cfg = effective_config(&cwd);
    apply_runtime_flags(&mut cfg, &p);

    let allowed_tools = flag_str(&p, "tools").map(|s| {
        s.split(',')
            .map(|x| x.trim().to_string())
            .filter(|x| !x.is_empty())
            .collect::<Vec<_>>()
    });
    let disallowed_tools = flag_str(&p, "disallowed-tools")
        .or_else(|| flag_str(&p, "disallowedTools"))
        .map(|s| {
            s.split(',')
                .map(|x| x.trim().to_string())
                .filter(|x| !x.is_empty())
                .collect::<Vec<_>>()
        })
        .unwrap_or_default();

    let mut run_cwd = cwd.clone();
    if let Some(wt_name) = flag_str(&p, "worktree").map(Some).or_else(|| if flag_bool(&p, "worktree") { Some(None) } else { None }) {
        match create_worktree(&cwd, wt_name, flag_str(&p, "worktree-ref")) {
            Ok(wt) => run_cwd = wt.path,
            Err(e) => die(&e),
        }
    }

    let resume_id = if let Some(q) = flag_str(&p, "resume") {
        let mut found = find_session(q, Some(&run_cwd)).or_else(|| find_session(q, None));
        if found.is_none() {
            let _ = pull_session_from_peers(Some(q), Some(&run_cwd), &cfg).await;
            found = find_session(q, Some(&run_cwd)).or_else(|| find_session(q, None));
        }
        let Some(f) = found else {
            die(&format!("no session matches \"{q}\" (`{COMMAND} sessions list`)"));
        };
        let f = reanchor_if_missing_cwd(&f.id, &run_cwd).unwrap_or(f);
        Some(f.id)
    } else if flag_bool(&p, "resume") || flag_bool(&p, "continue") {
        let mut list = list_sessions(Some(&run_cwd), false, 1);
        if list.is_empty() {
            let _ = pull_session_from_peers(None, Some(&run_cwd), &cfg).await;
            list = list_sessions(Some(&run_cwd), false, 1);
        }
        let Some(f) = list.into_iter().next() else {
            die(&format!("no saved session in {}", run_cwd.display()));
        };
        let f = reanchor_if_missing_cwd(&f.id, &run_cwd).unwrap_or(f);
        Some(f.id)
    } else {
        None
    };

    let mut initial_images: Vec<ImageAttachment> = Vec::new();
    if let Some(imgs) = p.multi.get("image") {
        for im in imgs {
            match load_image_attachment(Path::new(im), &run_cwd) {
                Ok(a) => initial_images.push(a),
                Err(e) => die(&e),
            }
        }
    }

    let prompt_text = if let Some(pf) = flag_str(&p, "prompt-file") {
        read_to_string(pf).unwrap_or_else(|e| die(&format!("read {pf}: {e}")))
    } else {
        p.pos.join(" ")
    };

    if flag_bool(&p, "print") || flag_bool(&p, "single") {
        if cfg.mode == "always-approve" && !explicit_always_approve {
            eprintln!("{COMMAND}: refusing saved always-approve mode in headless mode; pass --always-approve, --yolo, --dangerously-skip-permissions, or --permission-mode always-approve explicitly");
            return 2;
        }
        if prompt_text.trim().is_empty() {
            die("-p / --print requires a prompt");
        }
        let fmt = flag_str(&p, "output-format").unwrap_or("plain");
        let allow_declines = flag_bool(&p, "allow-declines");
        let trace_out = flag_str(&p, "trace-out").map(PathBuf::from);
        return run_headless(run_cwd, cfg, prompt_text, initial_images, resume_id, allowed_tools, disallowed_tools, fmt, allow_declines, trace_out).await;
    }

    let opts = TuiOpts {
        fullscreen: !flag_bool(&p, "no-alt-screen"),
        mouse: !flag_bool(&p, "no-mouse"),
        ascii: flag_bool(&p, "ascii") || env::var("BS_ASCII").ok().as_deref() == Some("1"),
        no_plan: flag_bool(&p, "no-plan") || !cfg.plan_mode,
        no_auto_update: flag_bool(&p, "no-auto-update"),
        initial_prompt: if prompt_text.trim().is_empty() { None } else { Some(prompt_text) },
        initial_images,
    };
    match run_tui(run_cwd, cfg, resume_id, allowed_tools, disallowed_tools, opts).await {
        Ok(code) => code,
        Err(e) => {
            eprintln!("{COMMAND}: {e}");
            1
        }
    }
}

async fn run_headless(
    cwd: PathBuf,
    cfg: BsConfig,
    prompt: String,
    images: Vec<ImageAttachment>,
    resume_id: Option<String>,
    allowed_tools: Option<Vec<String>>,
    disallowed_tools: Vec<String>,
    fmt: &str,
    allow_declines: bool,
    trace_out: Option<PathBuf>,
) -> i32 {
    if cfg.mode == "always-approve" {
        eprintln!("⚠  ALWAYS-APPROVE (--always-approve): commands run UNSANDBOXED and nothing asks before acting  ⚠");
    }
    let approval_cb: Option<crate::tools::ApprovalCallback> = Some(Arc::new(|_req: ApprovalRequest| {
        Box::pin(async { ApprovalDecision::Deny })
    }));
    let mut session = match AgentSession::start(cwd, cfg, resume_id.as_deref(), allowed_tools, disallowed_tools, approval_cb).await {
        Ok(s) => s,
        Err(e) => {
            if fmt == "json" {
                println!("{}", json!({ "ok": false, "code": "PROVIDER_ERROR", "error": e }));
            } else {
                eprintln!("{COMMAND}: {e}");
            }
            return 1;
        }
    };

    let (tx, mut rx) = mpsc::unbounded_channel::<AgentEvent>();
    let fmt_owned = fmt.to_string();
    let trace_clone = trace_out.clone();
    let drain = tokio::spawn(async move {
        let mut trace_f = trace_clone.and_then(|p| OpenOptions::new().create(true).append(true).open(p).ok());
        while let Some(ev) = rx.recv().await {
            if let Some(ref mut f) = trace_f {
                let _ = writeln!(f, "{ev:?}");
            }
            match fmt_owned.as_str() {
                "streaming-json" => {
                    let j = match &ev {
                        AgentEvent::TextDelta(t) => json!({ "type": "text_delta", "text": t }),
                        AgentEvent::ThinkingDelta(t) => json!({ "type": "thinking_delta", "text": t }),
                        AgentEvent::ToolStart { id, name, summary } => json!({ "type": "tool_start", "id": id, "name": name, "summary": summary }),
                        AgentEvent::ToolEnd { id, name, ok, output } => json!({ "type": "tool_end", "id": id, "name": name, "ok": ok, "output": output }),
                        AgentEvent::Stats(st) => json!({ "type": "stats", "stats": st }),
                        AgentEvent::Notice { text, level } => json!({ "type": "notice", "level": level, "text": text }),
                        AgentEvent::TurnDone { finish_reason, prompt_tokens, completion_tokens } => {
                            json!({ "type": "turn_done", "finishReason": finish_reason, "promptTokens": prompt_tokens, "completionTokens": completion_tokens })
                        }
                        _ => Value::Null,
                    };
                    if !j.is_null() {
                        println!("{j}");
                    }
                }
                "plain" | "text" => {
                    if let AgentEvent::ToolStart { name, .. } = &ev {
                        eprintln!("→ {name}");
                    }
                }
                _ => {}
            }
        }
    });

    let res = session.send_turn(&prompt, &images, Some(tx)).await;
    let _ = drain.await;
    session.shutdown().await;

    match res {
        Ok(out) => {
            if fmt == "json" {
                println!(
                    "{}",
                    serde_json::to_string_pretty(&json!({
                        "ok": true,
                        "sessionId": out.session_id,
                        "provider": out.provider_used,
                        "model": out.model_used,
                        "transport": out.transport,
                        "finishReason": out.finish_reason,
                        "promptTokens": out.prompt_tokens,
                        "completionTokens": out.completion_tokens,
                        "steps": out.steps,
                        "declined": out.declined,
                        "text": out.text,
                    }))
                    .unwrap_or_default()
                );
            } else if fmt != "streaming-json" {
                println!("{}", out.text);
                eprintln!(
                    "[{NAME}] end_turn · model {} · via {} · session {}",
                    out.model_used, out.transport, out.session_id
                );
            }
            if out.declined && !allow_declines { 3 } else { 0 }
        }
        Err((code, msg)) => {
            if fmt == "json" || fmt == "streaming-json" {
                println!("{}", json!({ "ok": false, "code": code.as_str(), "error": msg }));
            } else {
                eprintln!("{COMMAND}: {msg}");
            }
            1
        }
    }
}

async fn run_subcommand(sub: &str, rest: &[String], p: &ParsedArgs, cwd: &Path) -> i32 {
    let json_out = flag_bool(p, "json");
    match sub {
        "version" | "about" => {
            if flag_bool(p, "credits") {
                println!("{CREDITS_MD}");
            } else if json_out {
                println!("{}", json!({ "name": NAME, "command": COMMAND, "version": VERSION }));
            } else {
                println!("{NAME} {VERSION}");
            }
            0
        }
        "peerd" => {
            let bind = flag_str(p, "bind")
                .map(str::to_string)
                .unwrap_or_else(|| format!("0.0.0.0:{DEFAULT_PEERD_PORT}"));
            match run_peerd(&bind).await {
                Ok(()) => 0,
                Err(e) => { eprintln!("{COMMAND} peerd: {e}"); 1 }
            }
        }
        "peerd-cred" => {
            match ensure_server_credentials() {
                Ok((tok, _cert, _key, fp)) => {
                    println!("{}", json!({ "token": tok, "fingerprint": fp, "version": VERSION }));
                    0
                }
                Err(e) => { eprintln!("{COMMAND} peerd-cred: {e}"); 1 }
            }
        }
        "login" | "keys" => {
            if sub == "keys" && rest.is_empty() {
                let cfg = load_config();
                for (k, _) in all_keys(&cfg) {
                    println!("{k}");
                }
                return 0;
            }
            let prov = rest.first().map(String::as_str).unwrap_or("openrouter");
            if flag_bool(p, "status") {
                let cfg = load_config();
                let has = get_key(prov, &cfg).is_some();
                println!("{prov}: {}", if has { "configured" } else { "missing" });
                return if has { 0 } else { 1 };
            }
            if flag_bool(p, "import-env") {
                let cfg = load_config();
                let mut saved = false;
                for name in crate::config::key_env_for(prov, Some(&cfg)) {
                    if let Ok(v) = env::var(&name) {
                        if !v.trim().is_empty() {
                            if let Err(e) = save_key(prov, &v) { die(&e); }
                            println!("saved {prov} key from {name}");
                            saved = true;
                            break;
                        }
                    }
                }
                return if saved { 0 } else { eprintln!("no env key found for {prov}"); 1 };
            }
            let key = rest.get(1).cloned().unwrap_or_else(|| {
                eprint!("API key for {prov}: ");
                let mut line = String::new();
                let _ = std::io::stdin().read_line(&mut line);
                line.trim().to_string()
            });
            if key.is_empty() { die("empty key"); }
            if let Err(e) = save_key(prov, &key) { die(&e); }
            println!("saved key for {prov}");
            0
        }
        "logout" => {
            if flag_bool(p, "all") {
                let cfg = load_config();
                for k in all_keys(&cfg).keys() {
                    let _ = remove_key(k);
                }
                println!("removed all stored keys");
                return 0;
            }
            let prov = rest.first().map(String::as_str).unwrap_or("openrouter");
            match remove_key(prov) {
                Ok(true) => println!("removed key for {prov}"),
                Ok(false) => println!("no stored key for {prov}"),
                Err(e) => die(&e),
            }
            0
        }
        "config" => {
            let op = rest.first().map(String::as_str).unwrap_or("show");
            let mut cfg = if flag_bool(p, "project") { load_config() } else { load_config() };
            match op {
                "path" => { println!("{}", paths().config.display()); 0 }
                "show" => {
                    println!("{}", serde_json::to_string_pretty(&settings_view(&cfg)).unwrap_or_default());
                    0
                }
                "get" => {
                    let k = rest.get(1).unwrap_or_else(|| die("usage: config get <key>"));
                    match setting_value(&cfg, k) {
                        Ok(v) => { println!("{v}"); 0 }
                        Err(e) => die(&e),
                    }
                }
                "set" => {
                    let k = rest.get(1).unwrap_or_else(|| die("usage: config set <key> <value>"));
                    let v = rest.get(2..).map(|s| s.join(" ")).unwrap_or_default();
                    match apply_setting(&mut cfg, k, &v) {
                        Ok(meta) => {
                            if let Err(e) = save_config(&cfg) { die(&e); }
                            let val = setting_value(&cfg, meta.key).unwrap_or(Value::Null);
                            println!("{} = {val}", meta.key);
                            0
                        }
                        Err(e) => die(&e),
                    }
                }
                "unset" => {
                    let k = rest.get(1).unwrap_or_else(|| die("usage: config unset <key>"));
                    match unset_setting(&mut cfg, k) {
                        Ok(meta) => {
                            if let Err(e) = save_config(&cfg) { die(&e); }
                            println!("unset {}", meta.key);
                            0
                        }
                        Err(e) => die(&e),
                    }
                }
                _ => die(&format!("unknown config op {op}")),
            }
        }
        "providers" | "provider" => cmd_providers(rest, p, json_out).await,
        "peers" => cmd_peers(rest, p, cwd, json_out).await,
        "sync" => {
            let mut fake_rest = vec!["sync".to_string()];
            fake_rest.extend_from_slice(rest);
            cmd_peers(&fake_rest, p, cwd, json_out).await
        }
        "models" => cmd_models(p, json_out).await,
        "sessions" => cmd_sessions(rest, p, cwd, json_out),
        "export" => {
            let id = rest.first().unwrap_or_else(|| die("usage: export <session> [file]"));
            match export_session(id, json_out) {
                Ok(text) => {
                    if let Some(out) = flag_str(p, "output").or_else(|| rest.get(1).map(String::as_str)) {
                        if let Err(e) = std::fs::write(out, text) { die(&e.to_string()); }
                        println!("wrote {out}");
                    } else {
                        println!("{text}");
                    }
                    0
                }
                Err(e) => die(&e),
            }
        }
        "usage" => {
            let id = rest.first().map(String::as_str);
            let turn = rest.get(1).and_then(|s| s.parse::<usize>().ok());
            match usage_summary(id, turn) {
                Ok(v) => {
                    println!("{}", serde_json::to_string_pretty(&v).unwrap_or_default());
                    0
                }
                Err(e) => die(&e),
            }
        }
        "du" => {
            let du = disk_usage();
            println!("{}", serde_json::to_string_pretty(&du).unwrap_or_default());
            0
        }
        "inspect" => {
            let cfg = effective_config(cwd);
            let hp = hidden_paths(dirs::home_dir().as_deref(), Some(&paths().home), Some(cwd));
            let sk = list_skills(cwd, cfg.agents_skills);
            let m = get_mode(&cfg.mode);
            let obj = json!({
                "cwd": cwd,
                "provider": cfg.provider,
                "model": cfg.model,
                "mode": m.id,
                "sandbox": cfg.sandbox,
                "hiddenPaths": hp.len(),
                "mcpServers": cfg.mcp_servers.keys().collect::<Vec<_>>(),
                "skills": sk.iter().map(|s| &s.name).collect::<Vec<_>>(),
            });
            if json_out {
                println!("{}", serde_json::to_string_pretty(&obj).unwrap_or_default());
            } else {
                println!("cwd:          {}", cwd.display());
                println!("model:        {}:{} ({})", cfg.provider, cfg.model, cfg.harness_mode);
                println!("mode:         {} ({})", m.id, cfg.sandbox);
                println!("hidden paths: {}", hp.len());
                println!("skills:       {}", sk.iter().map(|s| s.name.as_str()).collect::<Vec<_>>().join(", "));
            }
            0
        }
        "doctor" => cmd_doctor(json_out).await,
        "mcp" => {
            let args: Vec<String> = env::args().skip(2).collect();
            match crate::mcp::run_mcp_cli(&args, json_out).await {
                Ok(code) => code,
                Err(e) => { eprintln!("{COMMAND} mcp: {e}"); 1 }
            }
        }
        "worktree" => {
            let op = rest.first().map(String::as_str).unwrap_or("list");
            match op {
                "list" | "show" => match list_worktrees(cwd) {
                    Ok(list) => {
                        for w in list { println!("{:<40} {:<18} {}", w.path.display(), w.branch, w.head); }
                        0
                    }
                    Err(e) => die(&e),
                },
                "create" => match create_worktree(cwd, rest.get(1).map(String::as_str), flag_str(p, "worktree-ref")) {
                    Ok(wt) => { println!("{} ({})", wt.path.display(), wt.branch); 0 }
                    Err(e) => die(&e),
                },
                "rm" | "remove" => {
                    let t = rest.get(1).unwrap_or_else(|| die("usage: worktree rm <path|name>"));
                    match remove_worktree(cwd, t, flag_bool(p, "force")) {
                        Ok(()) => { println!("removed worktree {t}"); 0 }
                        Err(e) => die(&e),
                    }
                }
                "gc" | "prune" => {
                    let age = flag_str(p, "max-age").and_then(|s| s.parse().ok()).unwrap_or(168);
                    match gc_worktrees(cwd, age, flag_bool(p, "dry-run"), flag_bool(p, "force")) {
                        Ok(list) => { println!("pruned {} worktree(s)", list.len()); 0 }
                        Err(e) => die(&e),
                    }
                }
                _ => die(&format!("unknown worktree op {op}")),
            }
        }
        "update" => {
            if flag_bool(p, "verify") {
                if let Ok(exe) = env::current_exe() {
                    if let Ok(hash) = crate::update::sha256_file(&exe) {
                        println!("verified binary {} · sha256 {}", exe.display(), hash);
                        return 0;
                    }
                }
                return 1;
            }
            let cfg = load_config();
            let opts = UpdateOptions {
                check: flag_bool(p, "check"),
                json: json_out,
                version: flag_str(p, "version").map(str::to_string),
                force: flag_bool(p, "force"),
                channel: if flag_bool(p, "alpha") { Some(crate::update::Channel::Beta) } else if flag_bool(p, "stable") { Some(crate::update::Channel::Stable) } else { None },
            };
            run_update(&cfg, opts).await
        }
        "skills" => {
            let cfg = effective_config(cwd);
            for s in list_skills(cwd, cfg.agents_skills) {
                println!("{:<28} {:<10} {}", s.name, s.source, s.description);
            }
            0
        }
        "credits" => { println!("{CREDITS_MD}"); 0 }
        "completions" => {
            let sh = rest.first().map(String::as_str).unwrap_or("bash");
            let subs = SUBCOMMANDS.join(" ");
            if sh == "bash" {
                println!("_{COMMAND}() {{ local cur=\"${{COMP_WORDS[COMP_CWORD]}}\"; COMPREPLY=( $(compgen -W \"{subs}\" -- \"$cur\") ); }}\ncomplete -o default -F _{COMMAND} {COMMAND}");
            } else if sh == "zsh" {
                println!("#compdef {COMMAND}\n_{COMMAND}() {{ compadd -- {subs}; }}\ncompdef _{COMMAND} {COMMAND}");
            } else if sh == "fish" {
                for s in SUBCOMMANDS {
                    println!("complete -c {COMMAND} -n __fish_use_subcommand -a {s}");
                }
            } else {
                die(&format!("usage: {COMMAND} completions <bash|zsh|fish>"));
            }
            0
        }
        _ => 1,
    }
}

async fn cmd_providers(rest: &[String], p: &ParsedArgs, json_out: bool) -> i32 {
    let sub = rest.first().map(String::as_str).unwrap_or("list");
    let mut cfg = load_config();
    match sub {
        "list" => {
            if json_out {
                println!("{}", serde_json::to_string_pretty(&settings_view(&cfg)["providers"]).unwrap_or_default());
                return 0;
            }
            println!("{:<14} {:<40} {}", "openrouter", "https://openrouter.ai/api/v1", if get_key("openrouter", &cfg).is_some() { "key ok" } else { "key missing" });
            for (name, pc) in &cfg.providers {
                let tun = pc.ssh_tunnel.as_ref().map(|t| format!("ssh {}:{}", t.host, t.remote_port)).unwrap_or_default();
                let act = if cfg.provider == *name { "  (active)" } else { "" };
                println!("{:<14} {:<40} {} models {}{}{}", name, pc.base_url, pc.models.len(), if pc.no_key == Some(true) { "no-key" } else { "key" }, if tun.is_empty() { String::new() } else { format!(" · {tun}") }, act);
            }
            0
        }
        "use" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: providers use <name>"));
            if name != "openrouter" && !cfg.providers.contains_key(name.as_str()) {
                die(&format!("unknown provider {name}"));
            }
            cfg.provider = name.to_string();
            if let Some(m) = cfg.providers.get(name.as_str()).and_then(|p| p.models.first()) {
                cfg.model = m.clone();
            }
            let _ = save_config(&cfg);
            println!("provider = {}, default_model = {}", cfg.provider, cfg.model);
            0
        }
        "add" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: providers add <name> [--base-url URL] [--ssh-tunnel host:port] [--models a,b]"));
            let mut base_url = flag_str(p, "base-url").unwrap_or("").to_string();
            let mut ssh_tunnel = None;
            if let Some(tun) = flag_str(p, "ssh-tunnel") {
                let parts: Vec<&str> = tun.split(':').collect();
                match parts.as_slice() {
                    [host, port_s] => {
                        if !valid_ssh_host(host) { die(&format!("invalid ssh host {host}")); }
                        let rp: u16 = port_s.parse().unwrap_or_else(|_| die("bad ssh-tunnel port"));
                        ssh_tunnel = Some(SshTunnelConfig { host: (*host).into(), remote_port: rp, remote_host: Some("127.0.0.1".into()), local_port: None });
                        if base_url.is_empty() { base_url = format!("http://127.0.0.1:{rp}/v1"); }
                    }
                    [host, rhost, port_s] => {
                        if !valid_ssh_host(host) { die(&format!("invalid ssh host {host}")); }
                        if !valid_ssh_host(rhost) { die(&format!("invalid remote host {rhost}")); }
                        let rp: u16 = port_s.parse().unwrap_or_else(|_| die("bad ssh-tunnel port"));
                        ssh_tunnel = Some(SshTunnelConfig { host: (*host).into(), remote_port: rp, remote_host: Some((*rhost).into()), local_port: None });
                        if base_url.is_empty() { base_url = format!("http://127.0.0.1:{rp}/v1"); }
                    }
                    _ => die("usage: --ssh-tunnel <host:port>"),
                }
            } else if let Some(pr) = preset(name) {
                if base_url.is_empty() { base_url = pr.base_url.to_string(); }
            }
            let models: Vec<String> = flag_str(p, "models")
                .map(|s| s.split(',').map(|x| x.trim().to_string()).filter(|x| !x.is_empty()).collect())
                .unwrap_or_default();
            let no_key = flag_bool(p, "no-key") || ssh_tunnel.is_some() || crate::local_opt::is_loopback_url(Some(&base_url));
            cfg.providers.insert(name.to_string(), ProviderConfig {
                base_url,
                models,
                no_key: if no_key { Some(true) } else { None },
                ssh_tunnel,
                ..Default::default()
            });
            if let Err(e) = save_config(&cfg) { die(&e); }
            println!("added provider {name}");
            0
        }
        "remove" | "rm" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: providers remove <name>"));
            cfg.providers.remove(name.as_str());
            let _ = save_config(&cfg);
            println!("removed provider {name}");
            0
        }
        "vision" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: providers vision <provider> <model>"));
            let model = rest.get(2).unwrap_or_else(|| die("usage: providers vision <provider> <model>"));
            if let Some(pc) = cfg.providers.get_mut(name.as_str()) {
                let v = pc.vision.get_or_insert_with(Vec::new);
                if !v.contains(model) { v.push(model.to_string()); }
                let _ = save_config(&cfg);
                println!("marked {name}:{model} as vision");
            } else {
                die(&format!("unknown provider {name}"));
            }
            0
        }
        "reasoning" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: providers reasoning <provider> <model> [--levels l1,l2]"));
            let model = rest.get(2).unwrap_or_else(|| die("usage: providers reasoning <provider> <model>"));
            if let Some(pc) = cfg.providers.get_mut(name.as_str()) {
                let r = pc.reasoning.get_or_insert_with(Vec::new);
                if !r.contains(model) { r.push(model.to_string()); }
                if let Some(lv) = flag_str(p, "levels") {
                    let levels: Vec<String> = lv.split(',').map(|x| x.trim().to_string()).filter(|x| !x.is_empty()).collect();
                    pc.reasoning_levels.get_or_insert_with(BTreeMap::new).insert(model.to_string(), levels);
                }
                let _ = save_config(&cfg);
                println!("marked {name}:{model} as reasoning");
            } else {
                die(&format!("unknown provider {name}"));
            }
            0
        }
        "detect" => {
            let mut found = Vec::new();
            for port in [11434u16, 1234, 8080, 8000] {
                if let Ok(txt) = crate::llm::http_get_text(&format!("http://127.0.0.1:{port}/v1/models"), None, 500).await {
                    if let Ok(v) = serde_json::from_str::<Value>(&txt) {
                        let ids: Vec<String> = v.get("data").and_then(|d| d.as_array()).map(|a| a.iter().filter_map(|m| m.get("id").and_then(|s| s.as_str()).map(str::to_string)).collect()).unwrap_or_default();
                        if !ids.is_empty() { found.push((port, ids)); }
                    }
                }
            }
            if found.is_empty() { println!("no local servers found"); }
            for (port, ids) in found { println!("127.0.0.1:{port}: {}", ids.join(", ")); }
            0
        }
        _ => die(&format!("unknown providers subcommand {sub}")),
    }
}

async fn cmd_peers(rest: &[String], p: &ParsedArgs, cwd: &Path, json_out: bool) -> i32 {
    let sub = rest.first().map(String::as_str).unwrap_or("list");
    let mut cfg = load_config();
    match sub {
        "list" => {
            let peers = cfg.peers.unwrap_or_default();
            if json_out { println!("{}", serde_json::to_string_pretty(&peers).unwrap_or_default()); return 0; }
            if peers.is_empty() { println!("no peers configured"); return 0; }
            for (n, peer) in peers {
                let pinfo = if let Some(u) = &peer.peerd_url { format!("peerd {u}") } else { format!("ssh {}", peer.ssh) };
                let auto = if peer.auto_sync == Some(true) { " · auto-sync" } else { "" };
                println!("{n:<12} {pinfo}{auto}");
            }
            0
        }
        "add" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: peers add <name> [--ssh host] [--fallback host] [--auto-sync] [--import]"));
            if !valid_peer_name(name) { die(&format!("invalid peer name {name}")); }
            let ssh = flag_str(p, "ssh").unwrap_or(name).to_string();
            if !valid_ssh_host(&ssh) { die(&format!("invalid ssh host {ssh}")); }
            let fallback_ssh = flag_str(p, "fallback").map(|s| {
                if !valid_ssh_host(s) { die(&format!("invalid fallback ssh host {s}")); }
                s.to_string()
            });
            let peer = PeerConfig {
                ssh,
                fallback_ssh,
                auto_sync: if flag_bool(p, "auto-sync") { Some(true) } else { None },
                ..Default::default()
            };
            cfg.peers.get_or_insert_with(BTreeMap::new).insert(name.to_string(), peer.clone());
            if let Err(e) = save_config(&cfg) { die(&e); }
            let pr = probe_peer(Some(name), &peer).await;
            if pr.reachable {
                let mut cfg2 = load_config();
                if let Some(p2) = cfg2.peers.as_mut().and_then(|m| m.get_mut(name.as_str())) {
                    if !pr.remote_home.is_empty() { p2.remote_home = Some(pr.remote_home.clone()); }
                    let _ = save_config(&cfg2);
                }
                println!("added peer {name} ({}, {}ms)", pr.target, pr.latency_ms);
            } else {
                println!("saved peer {name} (offline: {})", pr.error.unwrap_or_default());
            }
            if flag_bool(p, "import") || flag_bool(p, "api") || flag_bool(p, "local") || flag_bool(p, "with-key") {
                let explicit = flag_bool(p, "local") || flag_bool(p, "api");
                let l_w = if explicit { flag_bool(p, "local") || flag_bool(p, "import") } else { true };
                let a_w = if explicit { flag_bool(p, "api") || flag_bool(p, "import") } else { true };
                let wk = flag_bool(p, "with-key");
                if let Ok(ir) = import_from_peer(name, &peer, l_w, a_w, wk, flag_bool(p, "force")).await {
                    println!("  imported local: {} · api: {} · keys: {}", ir.imported_local.join(","), ir.imported_api.join(","), ir.imported_keys.join(","));
                }
            }
            0
        }
        "remove" | "rm" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: peers remove <name>"));
            if let Some(ps) = cfg.peers.as_mut() {
                ps.remove(name.as_str());
                if ps.is_empty() { cfg.peers = None; }
            }
            let _ = save_config(&cfg);
            println!("removed peer {name}");
            0
        }
        "status" => {
            let peers = cfg.peers.unwrap_or_default();
            let filter = rest.get(1).map(String::as_str);
            let list: Vec<(String, PeerConfig)> = match filter {
                Some(n) => vec![(n.to_string(), peers.get(n).cloned().unwrap_or_else(|| die(&format!("no peer {n}"))))],
                None => peers.into_iter().collect(),
            };
            if list.is_empty() { println!("no peers configured"); return 0; }
            let mut any_down = false;
            let mut rows = Vec::new();
            for (n, pc) in list {
                let pr = probe_peer(Some(&n), &pc).await;
                if !pr.reachable { any_down = true; }
                if json_out {
                    rows.push(json!({ "name": n, "probe": pr }));
                } else if pr.reachable {
                    let srvs: Vec<String> = pr.live_servers.iter().map(|s| format!("{}:[{}]", s.port, s.models.iter().take(3).cloned().collect::<Vec<_>>().join(","))).collect();
                    let srv_txt = if srvs.is_empty() { "no live local model servers".into() } else { srvs.join(" ") };
                    println!("ok  {n:<12} {} [{}] ({}ms · {}/{} · {}) · {srv_txt}", pr.target, pr.transport, pr.latency_ms, pr.os, pr.arch, pr.bscode_version);
                } else {
                    println!("NO  {n:<12} {}", pr.error.unwrap_or_else(|| "unreachable".into()));
                }
            }
            if json_out { println!("{}", serde_json::to_string_pretty(&rows).unwrap_or_default()); }
            if any_down { 1 } else { 0 }
        }
        "import" => {
            let name = rest.get(1).unwrap_or_else(|| die("usage: peers import <peer> [--local] [--api] [--with-key] [--force]"));
            let peers = cfg.peers.unwrap_or_default();
            let pc = peers.get(name.as_str()).unwrap_or_else(|| die(&format!("no peer {name}")));
            let explicit = flag_bool(p, "local") || flag_bool(p, "api");
            let l_w = if explicit { flag_bool(p, "local") } else { true };
            let a_w = if explicit { flag_bool(p, "api") } else { true };
            match import_from_peer(name, pc, l_w, a_w, flag_bool(p, "with-key"), flag_bool(p, "force")).await {
                Ok(ir) => {
                    println!("imported from {name} [{}]:", ir.transport);
                    println!("  local: {}", if ir.imported_local.is_empty() { "(none new)".into() } else { ir.imported_local.join(", ") });
                    println!("  api:   {}", if ir.imported_api.is_empty() { "(none new)".into() } else { ir.imported_api.join(", ") });
                    println!("  keys:  {}", if ir.imported_keys.is_empty() { "(none new)".into() } else { ir.imported_keys.join(", ") });
                    0
                }
                Err(e) => die(&e),
            }
        }
        "sync" => {
            let peers = cfg.peers.unwrap_or_default();
            let filter = rest.get(1).map(String::as_str);
            let list: Vec<(String, PeerConfig)> = match filter {
                Some(n) => vec![(n.to_string(), peers.get(n).cloned().unwrap_or_else(|| die(&format!("no peer {n}"))))],
                None => peers.into_iter().collect(),
            };
            if list.is_empty() { die("no peers configured"); }
            let dir = if flag_bool(p, "pull") { "pull" } else if flag_bool(p, "push") { "push" } else { "both" };
            let cwd_opt = if flag_bool(p, "cwd") { Some(cwd) } else { None };
            let since_days = flag_str(p, "since").and_then(|s| s.parse().ok()).unwrap_or(30);
            let mut out = Vec::new();
            for (n, pc) in list {
                match sync_sessions_with_peer(&n, &pc, SyncOptions {
                    direction: dir,
                    cwd: cwd_opt,
                    all: flag_bool(p, "all"),
                    since_days,
                    include_tmp: flag_bool(p, "include-tmp"),
                    dry_run: flag_bool(p, "dry-run"),
                    ..Default::default()
                }).await {
                    Ok(sum) => {
                        if json_out {
                            out.push(serde_json::to_value(&sum).unwrap_or(Value::Null));
                        } else {
                            let dr = if sum.dry_run { "[dry-run] " } else { "" };
                            println!("{dr}sync {}: pulled {}, pushed {}, skipped {} [{} · {}ms]", sum.peer, sum.pulled, sum.pushed, sum.skipped, sum.transport, sum.elapsed_ms);
                            for a in sum.actions.iter().take(12) {
                                println!("  {:<4} {} ({}) {}", a.action, &a.id[..a.id.len().min(8)], a.reason, a.cwd.as_deref().unwrap_or(""));
                            }
                        }
                    }
                    Err(e) => die(&e),
                }
            }
            if json_out { println!("{}", serde_json::to_string_pretty(&out).unwrap_or_default()); }
            0
        }
        "daemon" => {
            let op = rest.get(1).map(String::as_str).unwrap_or("status");
            let port = flag_str(p, "port").and_then(|s| s.parse().ok()).unwrap_or(DEFAULT_PEERD_PORT);
            match op {
                "install" => match install_daemon_service(port) {
                    Ok(msg) => { println!("{msg}"); 0 }
                    Err(e) => die(&e),
                },
                "pair" => {
                    let target = rest.get(2).unwrap_or_else(|| die("usage: peers daemon pair <peer> [--port 7473]"));
                    let peers = cfg.peers.unwrap_or_default();
                    let pc = peers.get(target.as_str()).unwrap_or_else(|| die(&format!("no peer {target}")));
                    match pair_peerd(target, pc, port).await {
                        Ok(cred) => { println!("paired peerd {target}: {} ({}...)", cred.url, &cred.fingerprint[..16]); 0 }
                        Err(e) => { eprintln!("{e}"); 1 }
                    }
                }
                _ => {
                    let st = crate::peerd::load_token_store();
                    println!("local fingerprint: {}", if st.fingerprint.is_empty() { "(uninitialized)" } else { &st.fingerprint });
                    for (k, c) in st.peers {
                        println!("paired peer {k:<12} {} ({}...)", c.url, &c.fingerprint[..c.fingerprint.len().min(16)]);
                    }
                    0
                }
            }
        }
        _ => die(&format!("unknown peers subcommand {sub}")),
    }
}

async fn cmd_models(p: &ParsedArgs, json_out: bool) -> i32 {
    let cfg = load_config();
    if flag_bool(p, "live") {
        let key = get_key("openrouter", &cfg);
        match fetch_openrouter_models(key.as_deref()).await {
            Ok(rows) => {
                let vis = flag_bool(p, "vision");
                let filtered: Vec<_> = rows.into_iter().filter(|r| !vis || r.vision).collect();
                if json_out {
                    println!("{}", serde_json::to_string_pretty(&filtered).unwrap_or_default());
                } else {
                    for r in filtered.iter().take(60) {
                        println!("{:<45} ctx={:<8} vis={:<5} free={}", r.id, r.context, r.vision, r.free);
                    }
                }
                return 0;
            }
            Err(e) => die(&e),
        }
    }
    let mut list = curated_free();
    list.extend(curated_deepseek());
    if flag_bool(p, "vision") {
        list.retain(|m| m.vision);
    }
    if json_out {
        println!("{}", serde_json::to_string_pretty(&list).unwrap_or_default());
        return 0;
    }
    for m in list {
        let spec = reasoning_for("openrouter", &m.id, &cfg);
        println!("{:<42} ctx={:<8} {}", m.id, m.context_window, describe_spec(&spec));
    }
    0
}

fn cmd_sessions(rest: &[String], p: &ParsedArgs, cwd: &Path, json_out: bool) -> i32 {
    let sub = rest.first().map(String::as_str).unwrap_or("list");
    let cwd_opt = if flag_bool(p, "all") { None } else { Some(cwd) };
    let limit = flag_str(p, "limit").and_then(|s| s.parse().ok()).unwrap_or(30);
    match sub {
        "list" => {
            let list = list_sessions(cwd_opt, flag_bool(p, "all"), limit);
            if json_out {
                println!("{}", serde_json::to_string_pretty(&list).unwrap_or_default());
                return 0;
            }
            for s in list {
                println!("{:<10} {:>3} turns  {:<30} {}", &s.id[..s.id.len().min(8)], s.turns, s.cwd, s.title);
            }
            0
        }
        "search" => {
            let q = rest.get(1).unwrap_or_else(|| die("usage: sessions search <text>"));
            let hits = search_sessions(q, None);
            if json_out { println!("{}", serde_json::to_string_pretty(&hits).unwrap_or_default()); return 0; }
            for s in hits { println!("{}  {}  {}", &s.id[..s.id.len().min(8)], s.cwd, s.title); }
            0
        }
        "delete" | "rm" => {
            let q = rest.get(1).unwrap_or_else(|| die("usage: sessions delete <id>"));
            match delete_session(q) {
                Ok(()) => { println!("deleted {q}"); 0 }
                Err(e) => die(&e),
            }
        }
        "rename" => {
            let q = rest.get(1).unwrap_or_else(|| die("usage: sessions rename <id> <title>"));
            let title = rest.get(2..).map(|s| s.join(" ")).unwrap_or_default();
            match rename_session(q, &title) {
                Ok(()) => { println!("renamed {q}"); 0 }
                Err(e) => die(&e),
            }
        }
        "show" => {
            let q = rest.get(1).unwrap_or_else(|| die("usage: sessions show <id>"));
            let Some(s) = find_session(q, None) else { die(&format!("no session {q}")); };
            if json_out {
                println!("{}", serde_json::to_string_pretty(&s).unwrap_or_default());
            } else {
                println!("id:    {}\ncwd:   {}\ntitle: {}\nfile:  {}", s.id, s.cwd, s.title, s.file.display());
            }
            0
        }
        _ => die(&format!("unknown sessions subcommand {sub}")),
    }
}

async fn cmd_doctor(json_out: bool) -> i32 {
    let cfg = load_config();
    let p = paths();
    let mut rows = Vec::new();
    let ok_line = |label: &str, detail: &str, rows: &mut Vec<Value>| {
        if json_out { rows.push(json!({ "ok": true, "check": label, "detail": detail })); }
        else { println!("ok   {label}: {detail}"); }
    };
    ok_line("runtime", &format!("{NAME} {VERSION} (native Rust binary)"), &mut rows);
    ok_line("bs_home", &p.home.display().to_string(), &mut rows);
    if get_key("openrouter", &cfg).is_some() {
        ok_line("openrouter", "key configured", &mut rows);
    }
    for (name, pc) in &cfg.providers {
        let key_s = if !provider_needs_key(name, &cfg) { "no-key" } else if get_key(name, &cfg).is_some() { "key ok" } else { "key missing" };
        ok_line(&format!("provider {name}"), &format!("{} ({key_s})", pc.base_url), &mut rows);
    }
    if let Some(peers) = &cfg.peers {
        for (name, peer) in peers {
            let pr = probe_peer(Some(name), peer).await;
            if pr.reachable {
                ok_line(&format!("peer {name}"), &format!("{} [{}] ({}ms)", pr.target, pr.transport, pr.latency_ms), &mut rows);
            } else if json_out {
                rows.push(json!({ "ok": false, "check": format!("peer {name}"), "detail": pr.error }));
            } else {
                println!("NO   peer {name}: {}", pr.error.unwrap_or_default());
            }
        }
    }
    let bwrap_ok = crate::mcp::has_executable("bwrap");
    ok_line("sandbox", if cfg!(target_os = "macos") { "sandbox-exec Seatbelt" } else if bwrap_ok { "bubblewrap (bwrap)" } else { "fallback (bwrap not installed)" }, &mut rows);
    let hp = hidden_paths(dirs::home_dir().as_deref(), Some(&p.home), None);
    ok_line("hidden paths", &format!("{} protected paths", hp.len()), &mut rows);
    if json_out {
        println!("{}", serde_json::to_string_pretty(&rows).unwrap_or_default());
    } else {
        println!("\n     provider={} model={} harness_mode={}", cfg.provider, cfg.model, cfg.harness_mode);
        println!("\nall good");
    }
    0
}

pub fn doc_text(topic: &str) -> &'static str {
    match topic.to_ascii_lowercase().as_str() {
        "commands" => COMMANDS_MD,
        "security" => SECURITY_MD,
        "changelog" => CHANGELOG_MD,
        "credits" => CREDITS_MD,
        _ => README_MD,
    }
}
