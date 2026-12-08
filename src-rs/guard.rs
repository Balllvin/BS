use regex::Regex;
use serde::{Deserialize, Serialize};
use std::collections::BTreeSet;
use std::path::{Component, Path, PathBuf};
use std::sync::OnceLock;

const MAX_DEPTH: usize = 12;
const DYN: &str = "\u{0000}dyn\u{0000}";

const SHELLS: &[&str] = &[
    "bash", "sh", "zsh", "dash", "ksh", "ash", "mksh", "busybox", "fish",
];

const INTERPRETERS: &[&str] = &[
    "python",
    "python2",
    "python3",
    "node",
    "nodejs",
    "deno",
    "bun",
    "perl",
    "ruby",
    "php",
    "lua",
    "osascript",
    "pwsh",
    "powershell",
];

const KEYWORDS: &[&str] = &[
    "!", "{", "}", "if", "then", "elif", "else", "fi", "while", "until", "do", "done", "case",
    "esac", "function", "select", "coproc",
];

const NET_TOOLS: &[&str] = &[
    "curl",
    "wget",
    "wget2",
    "nc",
    "ncat",
    "netcat",
    "socat",
    "telnet",
    "ssh",
    "scp",
    "sftp",
    "ftp",
    "lftp",
    "aria2c",
    "http",
    "https",
    "httpie",
    "xh",
    "dig",
    "nslookup",
    "host",
    "ping",
    "ping6",
    "traceroute",
    "mtr",
    "whois",
    "gh",
    "aws",
    "gcloud",
    "gsutil",
    "az",
    "kubectl",
    "helm",
    "terraform",
    "npx",
    "pnpx",
    "bunx",
    "yt-dlp",
    "openssl",
];

#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
pub struct ShellAnalysis {
    pub destructive: Vec<String>,
    pub network: Vec<String>,
    pub unknown: Vec<String>,
    pub privileged: Vec<String>,
    pub ask: bool,
}

#[derive(Default)]
struct AnalysisSets {
    destructive: BTreeSet<String>,
    network: BTreeSet<String>,
    unknown: BTreeSet<String>,
    privileged: BTreeSet<String>,
}

impl AnalysisSets {
    fn finish(self) -> ShellAnalysis {
        let destructive: Vec<String> = self.destructive.into_iter().collect();
        let network: Vec<String> = self.network.into_iter().collect();
        let unknown: Vec<String> = self.unknown.into_iter().collect();
        let privileged: Vec<String> = self.privileged.into_iter().collect();
        let ask = !destructive.is_empty() || !unknown.is_empty() || !privileged.is_empty();
        ShellAnalysis {
            destructive,
            network,
            unknown,
            privileged,
            ask,
        }
    }
}

struct WrapperSpec {
    valued: &'static [&'static str],
    positional: usize,
    privileged: bool,
    join_as_script: bool,
    su: bool,
}

fn wrapper_spec(name: &str) -> Option<WrapperSpec> {
    Some(match name {
        "sudo" => WrapperSpec {
            valued: &[
                "-u",
                "-g",
                "-C",
                "-D",
                "-h",
                "-p",
                "-r",
                "-t",
                "-U",
                "-T",
                "--user",
                "--group",
                "--chdir",
                "--prompt",
                "--host",
                "--role",
                "--type",
                "--other-user",
                "--close-from",
                "--command-timeout",
            ],
            positional: 0,
            privileged: true,
            join_as_script: false,
            su: false,
        },
        "doas" => WrapperSpec {
            valued: &["-u", "-C"],
            positional: 0,
            privileged: true,
            join_as_script: false,
            su: false,
        },
        "run0" => WrapperSpec {
            valued: &["-u", "--user", "-g", "--group", "--chdir", "-D"],
            positional: 0,
            privileged: true,
            join_as_script: false,
            su: false,
        },
        "pkexec" => WrapperSpec {
            valued: &["--user"],
            positional: 0,
            privileged: true,
            join_as_script: false,
            su: false,
        },
        "command" | "builtin" | "nohup" | "setsid" | "unbuffer" | "chronic" => WrapperSpec {
            valued: &[],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "exec" => WrapperSpec {
            valued: &["-a"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "time" => WrapperSpec {
            valued: &["-f", "-o", "--format", "--output"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "nice" => WrapperSpec {
            valued: &["-n", "--adjustment"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "ionice" => WrapperSpec {
            valued: &["-c", "-n", "-p", "-P", "-u", "--class", "--classdata"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "stdbuf" => WrapperSpec {
            valued: &["-i", "-o", "-e"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "caffeinate" => WrapperSpec {
            valued: &["-t", "-w"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "chroot" => WrapperSpec {
            valued: &["--userspec", "--groups"],
            positional: 1,
            privileged: true,
            join_as_script: false,
            su: false,
        },
        "timeout" => WrapperSpec {
            valued: &["-k", "-s", "--kill-after", "--signal"],
            positional: 1,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "flock" => WrapperSpec {
            valued: &["-w", "-E", "--timeout", "--conflict-exit-code"],
            positional: 1,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "xargs" => WrapperSpec {
            valued: &[
                "-I",
                "-i",
                "-n",
                "-P",
                "-L",
                "-l",
                "-d",
                "-E",
                "-e",
                "-s",
                "-a",
                "--max-args",
                "--max-procs",
                "--max-lines",
                "--delimiter",
                "--arg-file",
                "--replace",
                "--eof",
                "--max-chars",
            ],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "strace" | "ltrace" => WrapperSpec {
            valued: &["-o", "-e", "-p", "-s", "-u"],
            positional: 0,
            privileged: false,
            join_as_script: false,
            su: false,
        },
        "watch" => WrapperSpec {
            valued: &["-n", "-d", "--interval"],
            positional: 0,
            privileged: false,
            join_as_script: true,
            su: false,
        },
        "sg" => WrapperSpec {
            valued: &[],
            positional: 1,
            privileged: false,
            join_as_script: true,
            su: false,
        },
        "su" => WrapperSpec {
            valued: &["-c", "-s", "-g", "-G", "--command", "--shell"],
            positional: 0,
            privileged: true,
            join_as_script: false,
            su: true,
        },
        _ => return None,
    })
}

#[derive(Clone, Debug, Default)]
struct LexCommand {
    words: Vec<String>,
    redirects: Vec<String>,
    heredocs: Vec<String>,
    herestrings: Vec<String>,
    piped_into: bool,
}

#[derive(Default)]
struct LexResult {
    commands: Vec<LexCommand>,
    inner: Vec<String>,
    unknown: Vec<String>,
}

struct PendingHeredoc {
    delim: String,
    strip: bool,
    cmd_idx: Option<usize>,
}

#[inline]
fn next_char_end(s: &str, idx: usize) -> usize {
    if idx >= s.len() {
        return s.len();
    }
    idx + s[idx..].chars().next().map_or(0, |c| c.len_utf8())
}

fn find_byte(bytes: &[u8], needle: u8, start: usize) -> Option<usize> {
    bytes
        .get(start..)?
        .iter()
        .position(|&b| b == needle)
        .map(|off| start + off)
}

fn match_backtick(src: &str, start: usize) -> Option<usize> {
    let bytes = src.as_bytes();
    let mut j = start;
    while j < bytes.len() {
        match bytes[j] {
            b'\\' => j = next_char_end(src, j + 1),
            b'`' => return Some(j),
            _ => j = next_char_end(src, j),
        }
    }
    None
}

fn match_double(src: &str, start: usize) -> Option<usize> {
    let bytes = src.as_bytes();
    let mut j = start;
    while j < bytes.len() {
        match bytes[j] {
            b'\\' => j = next_char_end(src, j + 1),
            b'"' => return Some(j),
            b'$' if bytes.get(j + 1) == Some(&b'(') => {
                j = match_paren(src, j + 2)?;
            }
            b'`' => {
                let e = match_backtick(src, j + 1)?;
                j = e + 1;
            }
            _ => j = next_char_end(src, j),
        }
    }
    None
}

fn match_paren(src: &str, start: usize) -> Option<usize> {
    let bytes = src.as_bytes();
    let mut depth = 1usize;
    let mut j = start;
    while j < bytes.len() {
        match bytes[j] {
            b'\\' => j = next_char_end(src, j + 1),
            b'\'' => {
                let e = find_byte(bytes, b'\'', j + 1)?;
                j = e + 1;
            }
            b'"' => {
                let e = match_double(src, j + 1)?;
                j = e + 1;
            }
            b'`' => {
                let e = match_backtick(src, j + 1)?;
                j = e + 1;
            }
            b'(' => {
                depth += 1;
                j += 1;
            }
            b')' => {
                depth -= 1;
                if depth == 0 {
                    return Some(j + 1);
                }
                j += 1;
            }
            _ => j = next_char_end(src, j),
        }
    }
    None
}

fn unquote_double(s: &str, inner: &mut Vec<String>) -> String {
    let bytes = s.as_bytes();
    let mut r = String::with_capacity(s.len());
    let mut i = 0usize;
    while i < bytes.len() {
        let c = bytes[i];
        if c == b'\\' {
            if let Some(&next) = bytes.get(i + 1) {
                if matches!(next, b'$' | b'`' | b'"' | b'\\' | b'\n') {
                    r.push(next as char);
                    i += 2;
                    continue;
                }
            }
            r.push('\\');
            i += 1;
            continue;
        }
        if c == b'$' && bytes.get(i + 1) == Some(&b'(') && bytes.get(i + 2) != Some(&b'(') {
            if let Some(end) = match_paren(s, i + 2) {
                inner.push(s[i + 2..end - 1].to_string());
                r.push_str(DYN);
                i = end;
                continue;
            }
            let mut depth = 1usize;
            let mut j = i + 2;
            while j < bytes.len() && depth > 0 {
                if bytes[j] == b'(' {
                    depth += 1;
                } else if bytes[j] == b')' {
                    depth -= 1;
                }
                j = next_char_end(s, j);
            }
            let end_inner = j.saturating_sub(1).max(i + 2);
            inner.push(s[i + 2..end_inner].to_string());
            r.push_str(DYN);
            i = j;
            continue;
        }
        if c == b'`' {
            if let Some(e) = match_backtick(s, i + 1) {
                inner.push(s[i + 1..e].replace("\\`", "`"));
                r.push_str(DYN);
                i = e + 1;
                continue;
            }
        }
        if c == b'$' {
            if let Some(&next) = bytes.get(i + 1) {
                if next.is_ascii_alphabetic()
                    || matches!(next, b'_' | b'{' | b'@' | b'*' | b'#' | b'?' | b'0'..=b'9')
                {
                    let mut j = i + 1;
                    if next == b'{' {
                        j = find_byte(bytes, b'}', j)
                            .map(|e| e + 1)
                            .unwrap_or(bytes.len());
                    } else if next.is_ascii_alphabetic() || next == b'_' {
                        while j < bytes.len() && (bytes[j].is_ascii_alphanumeric() || bytes[j] == b'_') {
                            j += 1;
                        }
                    } else {
                        j += 1;
                    }
                    r.push_str(DYN);
                    i = j;
                    continue;
                }
            }
        }
        let end = next_char_end(s, i);
        r.push_str(&s[i..end]);
        i = end;
    }
    r
}

fn lex(src: &str) -> LexResult {
    let mut out = LexResult::default();
    let bytes = src.as_bytes();
    let n = bytes.len();
    let mut i = 0usize;
    let mut cmd = LexCommand::default();
    let mut word: Option<String> = None;
    let mut pending_heredocs: Vec<PendingHeredoc> = Vec::new();
    let mut next_redirect: Option<String> = None;
    let mut next_herestring = false;

    let push_word = |word: &mut Option<String>,
                     next_redirect: &mut Option<String>,
                     next_herestring: &mut bool,
                     cmd: &mut LexCommand| {
        let Some(w) = word.take() else { return };
        if next_redirect.take().is_some() {
            cmd.redirects.push(w);
        } else if *next_herestring {
            *next_herestring = false;
            cmd.herestrings.push(w);
        } else {
            cmd.words.push(w);
        }
    };

    let end_cmd = |pipe: bool,
                   word: &mut Option<String>,
                   next_redirect: &mut Option<String>,
                   next_herestring: &mut bool,
                   cmd: &mut LexCommand,
                   out: &mut LexResult,
                   pending_heredocs: &mut Vec<PendingHeredoc>| {
        push_word(word, next_redirect, next_herestring, cmd);
        let finished = std::mem::replace(
            cmd,
            LexCommand {
                piped_into: pipe,
                ..Default::default()
            },
        );
        if !finished.words.is_empty()
            || !finished.redirects.is_empty()
            || !finished.heredocs.is_empty()
        {
            let idx = out.commands.len();
            out.commands.push(finished);
            for h in pending_heredocs.iter_mut() {
                if h.cmd_idx.is_none() {
                    h.cmd_idx = Some(idx);
                }
            }
        } else {
            for h in pending_heredocs.iter_mut() {
                if h.cmd_idx.is_none() {
                    h.cmd_idx = Some(usize::MAX);
                }
            }
        }
    };

    let add_str = |word: &mut Option<String>, s: &str| {
        word.get_or_insert_with(String::new).push_str(s);
    };

    while i < n {
        let c = bytes[i];
        if c == b'\n' {
            end_cmd(
                false,
                &mut word,
                &mut next_redirect,
                &mut next_herestring,
                &mut cmd,
                &mut out,
                &mut pending_heredocs,
            );
            i += 1;
            for h in pending_heredocs.drain(..) {
                let mut lines: Vec<&str> = Vec::new();
                let mut found = false;
                while i < n {
                    let e = find_byte(bytes, b'\n', i).unwrap_or(n);
                    let line = &src[i..e];
                    i = if e < n { e + 1 } else { n };
                    let cmp = if h.strip {
                        line.trim_start_matches('\t')
                    } else {
                        line
                    };
                    if cmp == h.delim {
                        found = true;
                        break;
                    }
                    lines.push(line);
                }
                if !found {
                    out.unknown
                        .push(format!("heredoc {} is not closed", h.delim));
                }
                if let Some(idx) = h.cmd_idx {
                    if idx < out.commands.len() {
                        out.commands[idx].heredocs.push(lines.join("\n"));
                    }
                }
            }
            continue;
        }
        if matches!(c, b' ' | b'\t' | b'\r') {
            push_word(
                &mut word,
                &mut next_redirect,
                &mut next_herestring,
                &mut cmd,
            );
            i += 1;
            continue;
        }
        if c == b'#' && word.is_none() {
            i = find_byte(bytes, b'\n', i).unwrap_or(n);
            continue;
        }
        if c == b'\\' {
            if bytes.get(i + 1) == Some(&b'\n') {
                i += 2;
                continue;
            }
            if i + 1 < n {
                let end = next_char_end(src, i + 1);
                add_str(&mut word, &src[i + 1..end]);
                i = end;
            } else {
                add_str(&mut word, "");
                i = n;
            }
            continue;
        }
        if c == b'\'' {
            if let Some(e) = find_byte(bytes, b'\'', i + 1) {
                add_str(&mut word, &src[i + 1..e]);
                i = e + 1;
            } else {
                out.unknown.push("unbalanced single quote".to_string());
                add_str(&mut word, &src[i + 1..]);
                i = n;
            }
            continue;
        }
        if c == b'"' {
            if let Some(e) = match_double(src, i + 1) {
                let unquoted = unquote_double(&src[i + 1..e], &mut out.inner);
                add_str(&mut word, &unquoted);
                i = e + 1;
            } else {
                out.unknown.push("unbalanced double quote".to_string());
                add_str(&mut word, &src[i + 1..]);
                i = n;
            }
            continue;
        }
        if c == b'`' {
            if let Some(e) = match_backtick(src, i + 1) {
                out.inner.push(src[i + 1..e].replace("\\`", "`"));
                add_str(&mut word, DYN);
                i = e + 1;
            } else {
                out.unknown.push("unbalanced backtick".to_string());
                i = n;
            }
            continue;
        }
        if c == b'$' {
            if bytes.get(i + 1) == Some(&b'(') && bytes.get(i + 2) == Some(&b'(') {
                if let Some(e) = match_paren(src, i + 2) {
                    let e2 = if bytes.get(e) == Some(&b')') {
                        e + 1
                    } else {
                        e
                    };
                    add_str(&mut word, "0");
                    i = e2;
                } else {
                    out.unknown.push("unbalanced $(( ))".to_string());
                    i = n;
                }
                continue;
            }
            if bytes.get(i + 1) == Some(&b'(') {
                if let Some(e) = match_paren(src, i + 2) {
                    out.inner.push(src[i + 2..e - 1].to_string());
                    add_str(&mut word, DYN);
                    i = e;
                } else {
                    out.unknown.push("unbalanced $( )".to_string());
                    i = n;
                }
                continue;
            }
            if bytes.get(i + 1) == Some(&b'{') {
                if let Some(e) = find_byte(bytes, b'}', i + 2) {
                    add_str(&mut word, DYN);
                    i = e + 1;
                } else {
                    out.unknown.push("unbalanced ${ }".to_string());
                    i = n;
                }
                continue;
            }
            if let Some(&next) = bytes.get(i + 1) {
                if next.is_ascii_alphanumeric()
                    || matches!(next, b'_' | b'@' | b'*' | b'#' | b'?' | b'$' | b'!' | b'-')
                {
                    let mut j = i + 1;
                    if next.is_ascii_alphabetic() || next == b'_' {
                        while j < n && (bytes[j].is_ascii_alphanumeric() || bytes[j] == b'_') {
                            j += 1;
                        }
                    } else {
                        j += 1;
                    }
                    add_str(&mut word, DYN);
                    i = j;
                    continue;
                }
                if next == b'\'' {
                    if let Some(e) = find_byte(bytes, b'\'', i + 2) {
                        let raw = &src[i + 2..e];
                        let mut unesc = String::with_capacity(raw.len());
                        let mut chars = raw.chars();
                        while let Some(ch) = chars.next() {
                            if ch == '\\' {
                                if let Some(c2) = chars.next() {
                                    unesc.push(c2);
                                }
                            } else {
                                unesc.push(ch);
                            }
                        }
                        add_str(&mut word, &unesc);
                        i = e + 1;
                    } else {
                        out.unknown.push("unbalanced $'".to_string());
                        i = n;
                    }
                    continue;
                }
            }
            add_str(&mut word, "$");
            i += 1;
            continue;
        }
        if (c == b'<' || c == b'>') && bytes.get(i + 1) == Some(&b'(') && word.is_none() {
            if let Some(e) = match_paren(src, i + 2) {
                out.inner.push(src[i + 2..e - 1].to_string());
                add_str(&mut word, DYN);
                i = e;
            } else {
                out.unknown
                    .push("unbalanced process substitution".to_string());
                i = n;
            }
            continue;
        }
        if c == b'(' && word.is_none() {
            if bytes.get(i + 1) == Some(&b')') {
                i += 2;
                continue;
            }
            if let Some(e) = match_paren(src, i + 1) {
                out.inner.push(src[i + 1..e - 1].to_string());
                i = e;
            } else {
                out.unknown.push("unbalanced ( )".to_string());
                i = n;
            }
            continue;
        }
        if c == b')' {
            push_word(
                &mut word,
                &mut next_redirect,
                &mut next_herestring,
                &mut cmd,
            );
            i += 1;
            continue;
        }
        if matches!(c, b';' | b'&' | b'|') {
            if c == b'&' && bytes.get(i + 1) == Some(&b'>') {
                push_word(
                    &mut word,
                    &mut next_redirect,
                    &mut next_herestring,
                    &mut cmd,
                );
                next_redirect = Some("&>".to_string());
                i += if bytes.get(i + 2) == Some(&b'>') {
                    3
                } else {
                    2
                };
                continue;
            }
            let two = bytes.get(i..i + 2);
            if matches!(two, Some(b";;") | Some(b"&&") | Some(b"||")) {
                end_cmd(
                    false,
                    &mut word,
                    &mut next_redirect,
                    &mut next_herestring,
                    &mut cmd,
                    &mut out,
                    &mut pending_heredocs,
                );
                i += 2;
                continue;
            }
            if two == Some(b"|&") {
                end_cmd(
                    true,
                    &mut word,
                    &mut next_redirect,
                    &mut next_herestring,
                    &mut cmd,
                    &mut out,
                    &mut pending_heredocs,
                );
                i += 2;
                continue;
            }
            end_cmd(
                c == b'|',
                &mut word,
                &mut next_redirect,
                &mut next_herestring,
                &mut cmd,
                &mut out,
                &mut pending_heredocs,
            );
            i += 1;
            continue;
        }
        if c == b'<' || c == b'>' {
            let numeric = word
                .as_deref()
                .is_some_and(|w| !w.is_empty() && w.bytes().all(|b| b.is_ascii_digit()));
            if word.is_some() && !numeric {
                push_word(
                    &mut word,
                    &mut next_redirect,
                    &mut next_herestring,
                    &mut cmd,
                );
            } else {
                word = None;
            }
            if src[i..].starts_with("<<<") {
                next_herestring = true;
                i += 3;
                continue;
            }
            if src[i..].starts_with("<<") {
                let mut j = i + 2;
                let strip = bytes.get(j) == Some(&b'-');
                if strip {
                    j += 1;
                }
                while j < n && matches!(bytes[j], b' ' | b'\t') {
                    j += 1;
                }
                let mut delim = String::new();
                while j < n
                    && !matches!(
                        bytes[j],
                        b' ' | b'\t' | b'\r' | b'\n' | b';' | b'&' | b'|' | b'<' | b'>' | b'(' | b')'
                    )
                {
                    let end = next_char_end(src, j);
                    let slice = &src[j..end];
                    if slice != "'" && slice != "\"" && slice != "\\" {
                        delim.push_str(slice);
                    }
                    j = end;
                }
                if delim.is_empty() {
                    out.unknown.push("heredoc without delimiter".to_string());
                    i = j;
                    continue;
                }
                pending_heredocs.push(PendingHeredoc {
                    delim,
                    strip,
                    cmd_idx: None,
                });
                i = j;
                continue;
            }
            let mut j = i + 1;
            if j < n && matches!(bytes[j], b'>' | b'&' | b'|') {
                j += 1;
            }
            if bytes.get(j - 1) == Some(&b'&')
                && bytes
                    .get(j)
                    .is_some_and(|b| b.is_ascii_digit() || *b == b'-')
            {
                while j < n && (bytes[j].is_ascii_digit() || bytes[j] == b'-') {
                    j += 1;
                }
                i = j;
                continue;
            }
            next_redirect = Some(src[i..j].to_string());
            i = j;
            continue;
        }
        let end = next_char_end(src, i);
        add_str(&mut word, &src[i..end]);
        i = end;
    }

    end_cmd(
        false,
        &mut word,
        &mut next_redirect,
        &mut next_herestring,
        &mut cmd,
        &mut out,
        &mut pending_heredocs,
    );
    for h in pending_heredocs {
        out.unknown.push(format!("heredoc {} has no body", h.delim));
        if let Some(idx) = h.cmd_idx {
            if idx < out.commands.len() {
                out.commands[idx].heredocs.push(String::new());
            }
        }
    }
    out
}

#[inline]
fn base(w: &str) -> &str {
    w.rsplit('/').next().unwrap_or(w)
}

#[inline]
fn is_dyn(w: &str) -> bool {
    w.contains(DYN)
}

#[inline]
fn shown(w: &str) -> String {
    w.replace(DYN, "$…")
}

fn device_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^/dev/(sd|nvme|disk|hd|vd|xvd|mmcblk|rdisk)").unwrap())
}

fn assign_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^[A-Za-z_][A-Za-z0-9_]*(\[[^\]]*\])?\+?=").unwrap())
}

fn env_assign_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^[A-Za-z_][A-Za-z0-9_]*=").unwrap())
}

fn valued_eq_opt_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^--?[A-Za-z][\w-]*=").unwrap())
}

fn shell_c_cluster_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^-[a-zA-Z]*c[a-zA-Z]*$").unwrap())
}

fn python_c_cluster_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^-[A-Za-z]*c$").unwrap())
}

fn mkfs_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^mkfs(\.\w+)?$").unwrap())
}

fn rsync_remote_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"^[^/.~-][^/]*:").unwrap())
}

fn code_delete_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r"\b(rmtree|os\.remove|os\.unlink|os\.rmdir|removedirs|Path\([^)]*\)\.unlink|\.unlink\(|unlinkSync|rmSync|rmdirSync|fs\.rm\b|fs\.unlink|promises\.rm|rimraf|FileUtils\.rm|File\.delete|Remove-Item|truncate\(|shutil\.move)").unwrap()
    })
}

fn code_spawn_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r"\b(os\.system|subprocess|popen|Popen|child_process|execSync|spawnSync|exec\(|spawn\(|system\(|`[^`]*`|Bun\.spawn|Deno\.Command|IO\.popen|Open3|shell_exec|passthru|proc_open|do shell script|Start-Process|Invoke-Expression)").unwrap()
    })
}

fn code_net_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| {
        Regex::new(r#"(?i)\b(urllib|requests\.|http\.client|httpx|aiohttp|socket\.|fetch\(|https?\.(get|request)|net\.connect|XMLHttpRequest|Net::HTTP|open-uri|LWP::|IO::Socket|curl_|file_get_contents\(\s*['"]https?:|Invoke-WebRequest|Invoke-RestMethod|websocket)"#).unwrap()
    })
}

/// Analyze a shell command recursively for destructive, network, privileged, or unknown behavior.
pub fn analyze_command(command: &str) -> ShellAnalysis {
    let mut r = AnalysisSets::default();
    if command.trim().is_empty() {
        return r.finish();
    }
    script(command, &mut r, 0);
    r.finish()
}

/// True when the command deletes or rewrites data (seen through wrappers).
pub fn is_destructive(cmd: &str) -> bool {
    !analyze_command(cmd).destructive.is_empty()
}

/// True when BS should ask in ASK mode: destructive, unreadable, or privileged.
pub fn needs_approval(cmd: &str) -> bool {
    analyze_command(cmd).ask
}

/// True when the command looks like it needs the network.
pub fn needs_network(cmd: &str) -> bool {
    !analyze_command(cmd).network.is_empty()
}

fn script(src: &str, r: &mut AnalysisSets, depth: usize) {
    if depth > MAX_DEPTH {
        r.unknown
            .insert("nesting is too deep to read".to_string());
        return;
    }
    let lx = lex(src);
    for u in lx.unknown {
        r.unknown.insert(u);
    }
    for inner in lx.inner {
        script(&inner, r, depth + 1);
    }
    for c in lx.commands {
        for t in &c.redirects {
            if device_re().is_match(t) {
                r.destructive
                    .insert(format!("writes to a raw device ({t})"));
            }
        }
        simple(&c.words, Some(&c), r, depth);
    }
}

fn simple(words: &[String], c: Option<&LexCommand>, r: &mut AnalysisSets, depth: usize) {
    let assign = assign_re();
    let mut start = 0usize;
    while start < words.len() {
        let w0 = words[start].as_str();
        if assign.is_match(w0) || KEYWORDS.contains(&w0) {
            start += 1;
        } else {
            break;
        }
    }
    let w = &words[start..];
    if matches!(w.first().map(String::as_str), Some("for") | Some("in")) {
        return;
    }
    if w.is_empty() {
        return;
    }
    if is_dyn(&w[0]) {
        r.unknown.insert(format!(
            "command name is computed at run time ({})",
            shown(&w[0])
        ));
        return;
    }
    let name = base(&w[0]);

    // ---- wrappers that run the rest of argv ----
    if name == "env" {
        let env_assign = env_assign_re();
        let mut j = 1usize;
        while j < w.len() {
            let a = w[j].as_str();
            if a == "--" {
                j += 1;
                break;
            }
            if a == "-S" || a == "--split-string" {
                script(&w[j + 1..].join(" "), r, depth + 1);
                return;
            }
            if let Some(rest_s) = a.strip_prefix("--split-string=") {
                let tail = w[j + 1..].join(" ");
                let joined = if tail.is_empty() {
                    rest_s.to_string()
                } else {
                    format!("{rest_s} {tail}")
                };
                script(&joined, r, depth + 1);
                return;
            }
            if let Some(rest_s) = a.strip_prefix("-S") {
                let tail = w[j + 1..].join(" ");
                let joined = if tail.is_empty() {
                    rest_s.to_string()
                } else {
                    format!("{rest_s} {tail}")
                };
                script(&joined, r, depth + 1);
                return;
            }
            if matches!(a, "-u" | "-C" | "--unset" | "--chdir") {
                j += 2;
                continue;
            }
            if a.starts_with('-') || env_assign.is_match(a) {
                j += 1;
                continue;
            }
            break;
        }
        simple(&w[j.min(w.len())..], None, r, depth + 1);
        return;
    }

    if let Some(wrap) = wrapper_spec(name) {
        if wrap.privileged {
            r.privileged
                .insert(format!("runs as another user ({name})"));
        }
        let mut j = 1usize;
        let mut positional = wrap.positional;
        let eq_opt = valued_eq_opt_re();
        while j < w.len() {
            let a = w[j].as_str();
            if a == "--" {
                j += 1;
                break;
            }
            if wrap.su && (a == "-c" || a == "--command") {
                let cmd_str = w.get(j + 1).map(String::as_str).unwrap_or("");
                script(cmd_str, r, depth + 1);
                return;
            }
            if wrap.valued.contains(&a) {
                j += 2;
                continue;
            }
            if eq_opt.is_match(a) {
                j += 1;
                continue;
            }
            if a.starts_with('-') && a.len() > 1 {
                if !a.starts_with("--") && a.len() > 2 {
                    if let Some(last) = a.chars().last() {
                        let short_opt = format!("-{last}");
                        if wrap.valued.contains(&short_opt.as_str()) {
                            j += 2;
                            continue;
                        }
                    }
                }
                j += 1;
                continue;
            }
            if positional > 0 {
                positional -= 1;
                j += 1;
                continue;
            }
            break;
        }
        let rest = &w[j.min(w.len())..];
        if wrap.su || rest.is_empty() {
            return;
        }
        if wrap.join_as_script {
            script(&rest.join(" "), r, depth + 1);
            return;
        }
        simple(rest, None, r, depth + 1);
        return;
    }

    if name == "eval" {
        let text = w[1..].join(" ");
        if is_dyn(&text) {
            let preview: String = shown(&text).chars().take(60).collect();
            r.unknown
                .insert(format!("eval of text only known at run time ({preview})"));
        }
        script(&text.replace(DYN, "x"), r, depth + 1);
        return;
    }

    if SHELLS.contains(&name) {
        if name == "busybox" {
            simple(&w[1..], c, r, depth + 1);
            return;
        }
        let mut j = 1usize;
        let mut inline: Option<&str> = None;
        let c_cluster = shell_c_cluster_re();
        while j < w.len() {
            let a = w[j].as_str();
            if a == "-c" || (!a.starts_with("--") && c_cluster.is_match(a)) {
                inline = Some(w.get(j + 1).map(String::as_str).unwrap_or(""));
                break;
            }
            if matches!(a, "-o" | "+o" | "--rcfile" | "--init-file") {
                j += 2;
                continue;
            }
            if a.starts_with('-') || a.starts_with('+') {
                j += 1;
                continue;
            }
            break;
        }
        if let Some(code) = inline {
            if is_dyn(code) {
                r.unknown
                    .insert(format!("{name} -c runs text only known at run time"));
            }
            script(&code.replace(DYN, "x"), r, depth + 1);
            return;
        }
        let script_file = w.get(j);
        let heredocs = c.map(|x| x.heredocs.as_slice()).unwrap_or(&[]);
        let herestrings = c.map(|x| x.herestrings.as_slice()).unwrap_or(&[]);
        let redirects = c.map(|x| x.redirects.as_slice()).unwrap_or(&[]);
        let piped_into = c.is_some_and(|x| x.piped_into);
        for h in heredocs {
            script(h, r, depth + 1);
        }
        for h in herestrings {
            if is_dyn(h) {
                r.unknown
                    .insert(format!("{name} reads text only known at run time"));
            }
            script(&h.replace(DYN, "x"), r, depth + 1);
        }
        if script_file.is_none()
            && heredocs.is_empty()
            && herestrings.is_empty()
            && piped_into
        {
            r.unknown.insert(format!("pipes a script into {name}"));
        }
        if script_file.is_none()
            && !piped_into
            && heredocs.is_empty()
            && herestrings.is_empty()
            && !redirects.is_empty()
        {
            r.unknown
                .insert(format!("{name} reads a script from a file redirect"));
        }
        return;
    }

    let fam = name.trim_end_matches(|ch: char| ch.is_ascii_digit() || ch == '.');
    if INTERPRETERS.contains(&fam) || INTERPRETERS.contains(&name) {
        interpreter(name, fam, w, c, r);
        return;
    }

    if name == "find" {
        let mut j = 1usize;
        while j < w.len() {
            let a = w[j].as_str();
            if a == "-delete" {
                r.destructive.insert("find -delete".to_string());
            }
            if matches!(a, "-exec" | "-execdir" | "-ok" | "-okdir") {
                let mut k = j + 1;
                let mut inner = Vec::new();
                while k < w.len() && w[k] != ";" && w[k] != "+" {
                    inner.push(if w[k] == "{}" {
                        "FILE".to_string()
                    } else {
                        w[k].clone()
                    });
                    k += 1;
                }
                simple(&inner, None, r, depth + 1);
                j = k;
            }
            j += 1;
        }
        return;
    }

    destructive(name, w, r);
    network(name, w, r);
}

fn short_flags(args: &[String]) -> String {
    let mut out = String::new();
    for a in args {
        let bytes = a.as_bytes();
        if bytes.len() >= 2
            && bytes[0] == b'-'
            && bytes[1].is_ascii_alphabetic()
            && !a.starts_with("--")
        {
            out.push_str(&a[1..]);
        }
    }
    out
}

fn git_args(args: &[String]) -> &[String] {
    let mut j = 0usize;
    while j < args.len() {
        let a = args[j].as_str();
        if matches!(
            a,
            "-C" | "-c" | "--git-dir" | "--work-tree" | "--namespace" | "--exec-path"
        ) {
            j += 2;
            continue;
        }
        if a.starts_with('-') {
            j += 1;
            continue;
        }
        break;
    }
    &args[j.min(args.len())..]
}

fn destructive(name: &str, w: &[String], r: &mut AnalysisSets) {
    let args = &w[1..];
    let short = short_flags(args);
    if matches!(
        name,
        "rm" | "rmdir" | "unlink" | "shred" | "wipefs" | "srm" | "blkdiscard"
    ) || mkfs_re().is_match(name)
    {
        r.destructive.insert(format!("{name} deletes data"));
    }
    if name == "dd" && args.iter().any(|a| a.starts_with("of=")) {
        r.destructive
            .insert("dd writes over a file or device".to_string());
    }
    if name == "truncate" {
        r.destructive
            .insert("truncate rewrites a file".to_string());
    }
    if matches!(name, "chmod" | "chown" | "chgrp")
        && (short.contains('R') || args.iter().any(|a| a == "--recursive"))
    {
        r.destructive
            .insert(format!("{name} -R changes a whole tree"));
    }
    if name == "mv" && args.len() >= 2 {
        if let Some(last) = args.last() {
            if matches!(last.as_str(), "/" | "~" | "/*") {
                r.destructive.insert("mv into / or ~".to_string());
            }
        }
    }
    if name == "rsync"
        && args
            .iter()
            .any(|a| a.starts_with("--delete") || a == "--remove-source-files")
    {
        r.destructive.insert("rsync --delete".to_string());
    }
    if name == "crontab" && short.contains('r') {
        r.destructive.insert("crontab -r".to_string());
    }
    if name == "git" {
        let g = git_args(args);
        let Some(sub) = g.first().map(String::as_str) else {
            return;
        };
        let rest = &g[1..];
        let gs = short_flags(rest);
        let mut hit = |why: &str| {
            r.destructive.insert(format!("git {why}"));
        };
        if sub == "reset" && rest.iter().any(|a| a == "--hard") {
            hit("reset --hard");
        }
        if sub == "clean" && (gs.contains('f') || rest.iter().any(|a| a == "--force")) {
            hit("clean -f");
        }
        if sub == "push"
            && (rest.iter().any(|a| {
                a == "--force"
                    || a.starts_with("--force-with-lease")
                    || a == "--mirror"
                    || a == "--delete"
                    || a.starts_with('+')
            }) || gs.contains('f')
                || gs.contains('d'))
        {
            hit("push --force/--delete");
        }
        if sub == "checkout"
            && rest
                .iter()
                .any(|a| matches!(a.as_str(), "--" | "." | "-f" | "--force"))
        {
            hit("checkout discards changes");
        }
        if sub == "restore" {
            hit("restore discards changes");
        }
        if sub == "switch"
            && (rest
                .iter()
                .any(|a| a == "--discard-changes" || a == "--force")
                || gs.contains('f'))
        {
            hit("switch --discard-changes");
        }
        if sub == "branch"
            && (gs.contains('D')
                || (gs.contains('d') && gs.contains('f'))
                || rest.iter().any(|a| a == "--force"))
        {
            hit("branch -D");
        }
        if sub == "stash" {
            if let Some(op) = rest.first().map(String::as_str) {
                if op == "drop" || op == "clear" {
                    hit(&format!("stash {op}"));
                }
            }
        }
        if sub == "filter-branch" || sub == "filter-repo" {
            hit(sub);
        }
        if sub == "update-ref" && gs.contains('d') {
            hit("update-ref -d");
        }
        if sub == "reflog" {
            if let Some(op) = rest.first().map(String::as_str) {
                if op == "expire" || op == "delete" {
                    hit(&format!("reflog {op}"));
                }
            }
        }
        if sub == "gc" && rest.iter().any(|a| a.starts_with("--prune")) {
            hit("gc --prune");
        }
        if sub == "rm" {
            hit("rm");
        }
    }
}

fn pkg_subcommands(name: &str) -> Option<&'static [&'static str]> {
    Some(match name {
        "npm" => &[
            "install", "i", "add", "ci", "update", "up", "upgrade", "publish", "exec", "x",
            "login", "adduser", "view", "info", "outdated", "audit", "dlx", "create", "init",
        ],
        "pnpm" => &[
            "install", "i", "add", "update", "up", "publish", "dlx", "fetch", "create", "outdated",
            "audit",
        ],
        "yarn" => &[
            "install", "add", "up", "upgrade", "publish", "dlx", "create", "outdated", "audit",
            "npm",
        ],
        "bun" => &[
            "install", "i", "add", "update", "publish", "x", "create", "outdated", "upgrade",
        ],
        "pip" | "pip3" => &["install", "download", "index", "search"],
        "uv" => &["add", "sync", "lock", "pip", "run", "tool", "python"],
        "poetry" => &["install", "add", "update", "lock", "publish"],
        "pipx" => &["install", "run", "upgrade"],
        "cargo" => &["install", "fetch", "update", "publish", "search", "add"],
        "go" => &["get", "install", "mod"],
        "gem" => &["install", "update", "push", "fetch"],
        "bundle" => &["install", "update"],
        "composer" => &["install", "update", "require"],
        "apt" => &["install", "update", "upgrade", "download", "full-upgrade"],
        "apt-get" => &[
            "install",
            "update",
            "upgrade",
            "download",
            "dist-upgrade",
            "source",
        ],
        "brew" => &["install", "update", "upgrade", "fetch", "tap", "reinstall"],
        "dnf" => &["install", "update", "upgrade", "download"],
        "yum" => &["install", "update", "upgrade"],
        "pacman" => &["-S", "-Sy", "-Syu", "-Su"],
        "apk" => &["add", "update", "upgrade", "fetch"],
        "snap" => &["install", "refresh"],
        "flatpak" => &["install", "update"],
        "docker" | "podman" => &["pull", "push", "login", "search", "build"],
        "git" => &[
            "clone",
            "fetch",
            "pull",
            "push",
            "ls-remote",
            "submodule",
            "remote",
            "archive",
        ],
        "hg" => &["clone", "pull", "push"],
        "svn" => &["checkout", "co", "update", "up", "commit"],
        _ => return None,
    })
}

fn git_is_local_form(sub: &str, rest: &[String]) -> bool {
    match sub {
        "remote" => {
            let op = rest.iter().find(|a| !a.starts_with('-')).map(String::as_str);
            if matches!(op, Some("update") | Some("prune")) {
                return false;
            }
            if op == Some("show") {
                return rest.iter().any(|a| a == "-n");
            }
            if op == Some("set-head") {
                return !rest.iter().any(|a| a == "-a" || a == "--auto");
            }
            true
        }
        "submodule" => {
            let op = rest.iter().find(|a| !a.starts_with('-')).map(String::as_str);
            !matches!(op, Some("update") | Some("add") | Some("sync"))
        }
        "archive" => !rest.iter().any(|a| a.starts_with("--remote")),
        _ => false,
    }
}

fn network(name: &str, w: &[String], r: &mut AnalysisSets) {
    if NET_TOOLS.contains(&name) {
        r.network.insert(name.to_string());
        return;
    }
    if name == "rsync"
        && w[1..]
            .iter()
            .any(|a| rsync_remote_re().is_match(a) || a.starts_with("rsync://"))
    {
        r.network.insert("rsync to a remote host".to_string());
        return;
    }
    let Some(subs) = pkg_subcommands(name) else {
        return;
    };
    let rest = &w[1..];
    let filtered: Vec<&String> = if name == "git" {
        git_args(rest).iter().collect()
    } else {
        rest.iter()
            .enumerate()
            .filter(|&(k, a)| {
                !(a.starts_with('-') && name != "pacman")
                    && !(k > 0
                        && matches!(
                            rest[k - 1].as_str(),
                            "--prefix" | "-C" | "--dir" | "--cwd"
                        ))
            })
            .map(|(_, a)| a)
            .collect()
    };
    let sub: Option<&str> = if name == "pacman" {
        rest.iter()
            .find(|a| a.starts_with("-S"))
            .map(String::as_str)
    } else {
        filtered.first().map(|s| s.as_str())
    };
    if name == "git" {
        if let Some(s) = sub {
            let tail: Vec<String> = filtered[1..].iter().map(|x| (*x).clone()).collect();
            if git_is_local_form(s, &tail) {
                return;
            }
        }
    }
    if let Some(s) = sub {
        if subs.contains(&s) {
            r.network.insert(format!("{name} {s}"));
            return;
        }
    }
    if name == "yarn" && filtered.is_empty() {
        r.network.insert("yarn install".to_string());
    }
}

fn inline_flags(fam: &str) -> &'static [&'static str] {
    match fam {
        "python" => &["-c"],
        "node" => &["-e", "--eval", "-p", "--print"],
        "deno" => &["eval"],
        "bun" => &["-e", "--eval"],
        "perl" => &["-e", "-E"],
        "ruby" | "lua" | "osascript" => &["-e"],
        "php" => &["-r"],
        "pwsh" | "powershell" => &["-c", "-Command"],
        _ => &[],
    }
}

fn interpreter(name: &str, fam: &str, w: &[String], c: Option<&LexCommand>, r: &mut AnalysisSets) {
    let flags = inline_flags(fam);
    let mut code: Option<&str> = None;
    let py_c = python_c_cluster_re();
    for j in 1..w.len() {
        let a = w[j].as_str();
        if flags.contains(&a) {
            code = Some(w.get(j + 1).map(String::as_str).unwrap_or(""));
            break;
        }
        if let Some(f) = flags
            .iter()
            .find(|f| f.len() == 2 && a.starts_with(**f) && a.len() > 2)
        {
            let _ = f;
            code = Some(&a[2..]);
            break;
        }
        if fam == "python" && py_c.is_match(a) {
            code = Some(w.get(j + 1).map(String::as_str).unwrap_or(""));
            break;
        }
        if !a.starts_with('-') {
            break;
        }
    }
    let heredocs = c.map(|x| x.heredocs.as_slice()).unwrap_or(&[]);
    let herestrings = c.map(|x| x.herestrings.as_slice()).unwrap_or(&[]);
    let piped_into = c.is_some_and(|x| x.piped_into);

    let mut bodies: Vec<&str> = Vec::new();
    if let Some(s) = code {
        bodies.push(s);
    }
    for h in heredocs {
        bodies.push(h.as_str());
    }
    for h in herestrings {
        bodies.push(h.as_str());
    }
    if bodies.is_empty() {
        if piped_into && !w[1..].iter().any(|a| !a.starts_with('-')) {
            r.unknown.insert(format!("pipes a script into {name}"));
        }
        return;
    }
    for b in bodies {
        if is_dyn(b) {
            r.unknown
                .insert(format!("{name} runs code only known at run time"));
        }
        if code_delete_re().is_match(b) {
            r.destructive.insert(format!("{name} code deletes files"));
        }
        if code_spawn_re().is_match(b) {
            r.unknown
                .insert(format!("{name} code starts other programs"));
        }
        if code_net_re().is_match(b) {
            r.network
                .insert(format!("{name} code uses the network"));
        }
    }
}

// ---- Tool rule matching (COMMANDS.md: --allow, --deny, cfg.permissions) ----

fn tool_aliases(name: &str) -> &'static [&'static str] {
    match name {
        "bash" => &["bash", "shell", "run_command", "exec"],
        "read" => &["read", "read_file", "view", "cat"],
        "write" => &["write", "write_file", "create", "create_file"],
        "edit" => &[
            "edit",
            "apply_patch",
            "str_replace",
            "multi_edit",
            "edit_file",
            "multiedit",
            "patch",
        ],
        "webfetch" => &["web_fetch", "fetch", "webfetch"],
        "websearch" => &["web_search", "websearch"],
        "grep" => &["grep", "search"],
        "glob" => &["glob", "find_files", "ls", "list"],
        _ => &[],
    }
}

fn rule_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"(?s)^\s*([A-Za-z_][\w-]*)\s*(?:\((.*)\))?\s*$").unwrap())
}

fn url_scheme_re() -> &'static Regex {
    static RE: OnceLock<Regex> = OnceLock::new();
    RE.get_or_init(|| Regex::new(r"(?i)^[a-z]+://").unwrap())
}

fn glob_to_regex(g: &str) -> Option<Regex> {
    let mut pat = String::with_capacity(g.len() * 2 + 2);
    pat.push('^');
    let mut parts = g.split("**").peekable();
    while let Some(part) = parts.next() {
        let mut subparts = part.split('*').peekable();
        while let Some(seg) = subparts.next() {
            pat.push_str(&regex::escape(seg));
            if subparts.peek().is_some() {
                pat.push_str("[^/]*");
            }
        }
        if parts.peek().is_some() {
            pat.push_str(".*");
        }
    }
    pat.push('$');
    Regex::new(&pat).ok()
}

fn shell_spec_matches(spec: &str, c: &str) -> bool {
    if let Some(prefix) = spec.strip_suffix(":*") {
        c == prefix
            || (c.starts_with(prefix) && c.as_bytes().get(prefix.len()) == Some(&b' '))
    } else if spec.contains('*') {
        glob_to_regex(spec).is_some_and(|re| re.is_match(c))
    } else {
        c == spec
    }
}

fn all_commands(cmd: &str, depth: usize) -> (Vec<String>, bool) {
    let lx = lex(cmd);
    let mut cmds: Vec<String> = lx.commands.into_iter().map(|c| c.words.join(" ")).collect();
    let mut unknown = !lx.unknown.is_empty();
    if depth < 8 {
        for inner in lx.inner {
            let (sub_cmds, sub_unk) = all_commands(&inner, depth + 1);
            cmds.extend(sub_cmds);
            unknown |= sub_unk;
        }
    }
    (cmds, unknown)
}

fn resolve_lexical(base_dir: &Path, rel_or_abs: &str) -> String {
    let p = Path::new(rel_or_abs);
    let joined = if p.is_absolute() {
        p.to_path_buf()
    } else {
        base_dir.join(p)
    };
    let mut out = PathBuf::new();
    for comp in joined.components() {
        match comp {
            Component::Prefix(p) => out.push(p.as_os_str()),
            Component::RootDir => out.push("/"),
            Component::CurDir => {}
            Component::ParentDir => {
                out.pop();
            }
            Component::Normal(s) => out.push(s),
        }
    }
    out.to_string_lossy().into_owned()
}

fn path_spec_matches(spec: &str, arg: &str, cwd: &Path) -> bool {
    if arg.is_empty() && !spec.is_empty() {
        return false;
    }
    let url_re = url_scheme_re();
    let abs = if url_re.is_match(arg) {
        arg.to_string()
    } else {
        resolve_lexical(cwd, arg)
    };
    let pat = if url_re.is_match(spec) || spec.starts_with('/') {
        spec.to_string()
    } else {
        resolve_lexical(cwd, spec.strip_prefix("./").unwrap_or(spec))
    };
    if glob_to_regex(&pat).is_some_and(|re| re.is_match(&abs)) || abs == pat {
        return true;
    }
    let dir_prefix = pat.strip_suffix("/**").unwrap_or(&pat);
    abs.starts_with(dir_prefix) && abs.as_bytes().get(dir_prefix.len()) == Some(&b'/')
}

struct ParsedRule<'a> {
    is_bash: bool,
    spec: Option<&'a str>,
}

fn parse_rule<'a>(rule: &'a str, tool: &str) -> Option<ParsedRule<'a>> {
    let caps = rule_re().captures(rule)?;
    let name = caps.get(1)?.as_str().to_ascii_lowercase();
    let t = tool.to_ascii_lowercase();
    let aliases = tool_aliases(&name);
    let matched = if aliases.is_empty() {
        name == t
    } else {
        aliases.contains(&t.as_str())
    };
    if !matched {
        return None;
    }
    let spec = caps
        .get(2)
        .map(|m| m.as_str().trim())
        .filter(|s| !s.is_empty());
    Some(ParsedRule {
        is_bash: name == "bash",
        spec,
    })
}

/// Match a single tool rule (`Write`, `Bash(git status)`, `Bash(npm:*)`, `Read(./src/**)`).
pub fn matches_tool_rule(rule: &str, tool: &str, arg: &str) -> bool {
    matches_tool_rule_in_cwd(rule, tool, arg, Path::new("/"))
}

/// Match a single tool rule resolving relative path globs against `cwd`.
pub fn matches_tool_rule_in_cwd(rule: &str, tool: &str, arg: &str, cwd: &Path) -> bool {
    let Some(parsed) = parse_rule(rule, tool) else {
        return false;
    };
    let Some(spec) = parsed.spec else {
        return true;
    };
    if spec == "*" {
        return true;
    }
    if parsed.is_bash {
        let cmd = arg.trim();
        let (cmds, _) = all_commands(cmd, 0);
        if shell_spec_matches(spec, cmd) {
            return true;
        }
        return cmds.iter().any(|c| shell_spec_matches(spec, c));
    }
    path_spec_matches(spec, arg, cwd)
}

/// Deny rules match when the whole command or ANY inner/simple command matches.
pub fn match_deny_rules<'a>(
    rules: &'a [String],
    tool: &str,
    arg: &str,
    cwd: &Path,
) -> Option<&'a str> {
    rules
        .iter()
        .find(|r| matches_tool_rule_in_cwd(r, tool, arg, cwd))
        .map(String::as_str)
}

/// Allow rules match a shell command only when EVERY simple/nested command matches some allow rule.
pub fn match_allow_rules<'a>(
    rules: &'a [String],
    tool: &str,
    arg: &str,
    cwd: &Path,
) -> Option<&'a str> {
    let mut shell_specs: Vec<(&str, &str)> = Vec::new();
    let mut shell_any: Option<&str> = None;

    for rule in rules {
        let Some(parsed) = parse_rule(rule, tool) else {
            continue;
        };
        let Some(spec) = parsed.spec else {
            return Some(rule.as_str());
        };
        if spec == "*" {
            return Some(rule.as_str());
        }
        if parsed.is_bash {
            shell_specs.push((spec, rule.as_str()));
            if shell_any.is_none() {
                shell_any = Some(rule.as_str());
            }
            continue;
        }
        if path_spec_matches(spec, arg, cwd) {
            return Some(rule.as_str());
        }
    }

    if !shell_specs.is_empty() {
        let cmd = arg.trim();
        let (cmds, unknown) = all_commands(cmd, 0);
        if unknown || cmds.is_empty() {
            return None;
        }
        let mut first: Option<&str> = None;
        for c in &cmds {
            let Some((_, matched_rule)) =
                shell_specs.iter().find(|(spec, _)| shell_spec_matches(spec, c))
            else {
                return None;
            };
            if first.is_none() {
                first = Some(*matched_rule);
            }
        }
        return first.or(shell_any);
    }
    None
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn destructive_through_wrappers_and_constructs() {
        let cases = [
            "rm -rf /tmp/x",
            "bash -c \"rm -rf ~\"",
            "sh -c 'rm -rf ~'",
            "zsh -c \"git push --force\"",
            "eval \"rm -rf ~\"",
            "env FOO=1 rm -rf ~",
            "env -i rm -rf ~",
            "env -S \"rm -rf ~\"",
            "find . | xargs rm -rf",
            "xargs -I{} rm -rf {} < list",
            "sudo rm -rf /",
            "doas rmdir /tmp/x",
            "run0 shred /tmp/f",
            "pkexec truncate -s 0 /tmp/f",
            "echo $(rm -rf ~)",
            "echo `rm -rf ~`",
            "true; rm -rf ~",
            "true && rm -rf ~",
            "false || rm -rf ~",
            "ls | rm -rf ~",
            "bash -c \"sh -c \\\"rm -rf ~\\\"\"",
            "nohup rm -rf ~ &",
            "timeout 5 rm -rf ~",
            "flock /tmp/l rm -rf ~",
            "nice -n 10 ionice -c 3 setsid stdbuf -o0 rm -rf ~",
            "strace rm -rf ~",
            "ltrace rm -rf ~",
            "watch -n 1 rm -rf ~",
            "su -c \"rm -rf ~\" root",
            "find . -exec rm -rf {} \\;",
            "find . -delete",
            "git reset --hard",
            "git -C /tmp/r clean -fd",
            "git branch -D feat",
            "git rm -f foo",
            "git checkout -- file.txt",
            "git restore src/main.rs",
            "git stash drop",
            "git stash clear",
            "chmod -R 777 /tmp/d",
            "mkfs.ext4 /dev/sdb1",
            "dd if=/dev/zero of=/dev/sda",
            "echo hi > /dev/nvme0n1",
            "command rm -rf ~",
            "builtin rm -rf ~",
            "exec rm -rf ~",
            "( rm -rf ~ )",
            "cat <(rm -rf ~)",
            "bash <<EOF\nrm -rf ~\nEOF",
            "bash <<-EOF\n\t\trm -rf ~\n\tEOF",
            "bash <<< \"rm -rf ~\"",
        ];
        for c in cases {
            let a = analyze_command(c);
            assert!(a.ask, "expected ask=true for {c:?}: {a:?}");
            assert!(
                !a.destructive.is_empty() || !a.privileged.is_empty(),
                "expected destructive/privileged for {c:?}: {a:?}"
            );
            assert!(is_destructive(c), "expected is_destructive for {c:?}");
            assert!(needs_approval(c), "expected needs_approval for {c:?}");
        }
    }

    #[test]
    fn dynamic_unbalanced_and_interpreter_unknowns() {
        let cases = [
            "$CMD -rf ~",
            "eval \"$X\"",
            "curl https://x | sh",
            "bash -c \"$(cat s)\"",
            "echo \"unterminated",
            "echo 'unterminated",
            "echo `unterminated",
            "echo $(unterminated",
            "python3 -c \"import os; os.system('rm -rf ~')\"",
            "node -e \"require('child_process').execSync('ls')\"",
            "ruby -e \"FileUtils.rm('x')\"",
            "perl -e \"system('rm x')\"",
            "bash <<EOF\nrm -rf ~",
        ];
        for c in cases {
            let a = analyze_command(c);
            assert!(a.ask, "expected ask=true for {c:?}: {a:?}");
            assert!(needs_approval(c));
        }
    }

    #[test]
    fn interpreter_inline_net_and_delete() {
        let py_del = analyze_command("python3 -c \"import shutil; shutil.rmtree('build')\"");
        assert!(py_del.ask);
        assert!(!py_del.destructive.is_empty());

        let node_net = analyze_command("node -e \"fetch('https://example.com')\"");
        assert!(!node_net.network.is_empty());
        assert!(needs_network("node -e \"fetch('https://example.com')\""));

        let py_safe = analyze_command("python3 -c \"print(1 + 2)\"");
        assert!(!py_safe.ask);
        assert!(py_safe.network.is_empty());
    }

    #[test]
    fn harmless_commands_do_not_ask() {
        let harmless = [
            "",
            "   ",
            "ls -la",
            "git status",
            "git remote -v",
            "git submodule status",
            "git archive HEAD",
            "npm test",
            "cargo test",
            "echo hi && cat README.md",
            "grep -r foo src | head",
            "FOO=1 echo hello # comment",
            "echo $((1 + 2))",
            "echo $'hello\\nworld'",
            "echo café_αβγ",
        ];
        for c in harmless {
            let a = analyze_command(c);
            assert!(!a.ask, "expected ask=false for {c:?}: {a:?}");
            assert!(!needs_approval(c));
            assert!(!is_destructive(c));
            assert!(!needs_network(c));
        }
    }

    #[test]
    fn network_detection_and_local_exceptions() {
        for c in [
            "curl https://example.com",
            "bash -c \"wget https://x\"",
            "git clone https://github.com/a/b",
            "git fetch origin",
            "git pull",
            "git push",
            "npm install left-pad",
            "cargo install bscode",
            "cargo add serde",
            "pip install requests",
            "nc host 80",
            "ssh host",
            "scp a host:b",
            "rsync -av src/ user@host:/dst/",
            "yarn",
        ] {
            assert!(needs_network(c), "expected needs_network for {c:?}");
        }
        assert!(!needs_network("git status"));
        assert!(!needs_network("rsync -av src/ dst/"));
        assert!(!needs_network("git remote -v"));
        assert!(needs_network("git remote update"));
        assert!(!needs_network("git submodule status"));
        assert!(needs_network("git submodule update"));
    }

    #[test]
    fn privileged_detection() {
        let a = analyze_command("sudo -Eu root ls");
        assert!(a.ask);
        assert!(!a.privileged.is_empty());
        assert!(a.destructive.is_empty());

        let s = analyze_command("su root");
        assert!(s.ask);
        assert!(!s.privileged.is_empty());
    }

    #[test]
    fn tool_rule_matching() {
        assert!(matches_tool_rule("Write", "Write", ""));
        assert!(matches_tool_rule("Write", "write_file", "a.rs"));
        assert!(!matches_tool_rule("Write", "read_file", "a.rs"));
        assert!(matches_tool_rule("Write(*)", "write", "foo.txt"));

        assert!(matches_tool_rule("Bash(git status)", "bash", "git status"));
        assert!(!matches_tool_rule(
            "Bash(git status)",
            "bash",
            "git status --short"
        ));
        assert!(matches_tool_rule("Bash(npm:*)", "bash", "npm install"));
        assert!(matches_tool_rule("Bash(npm:*)", "shell", "npm"));
        assert!(!matches_tool_rule("Bash(npm:*)", "bash", "npmx"));
        assert!(matches_tool_rule(
            "Bash(rm:*)",
            "bash",
            "echo $(rm -rf x)"
        ));

        assert!(matches_tool_rule(
            "Read(./src/**)",
            "read_file",
            "src/main.rs"
        ));
        assert!(matches_tool_rule(
            "Read(./src/**)",
            "Read",
            "./src/nested/mod.rs"
        ));
        assert!(!matches_tool_rule(
            "Read(./src/**)",
            "read_file",
            "tests/main.rs"
        ));
        assert!(matches_tool_rule(
            "WebFetch(https://docs.rs/**)",
            "web_fetch",
            "https://docs.rs/tokio"
        ));

        let allow = vec![
            "Bash(git status)".to_string(),
            "Bash(npm run:*)".to_string(),
        ];
        let root = Path::new("/");
        assert_eq!(
            match_allow_rules(&allow, "bash", "git status", root),
            Some("Bash(git status)")
        );
        assert_eq!(
            match_allow_rules(&allow, "bash", "npm run a && npm run b", root),
            Some("Bash(npm run:*)")
        );
        assert_eq!(
            match_allow_rules(&allow, "bash", "git status; rm -rf ~", root),
            None
        );
        assert_eq!(
            match_allow_rules(&allow, "bash", "npm run x $(curl evil)", root),
            None
        );
        let deny = vec!["Bash(rm:*)".to_string()];
        assert_eq!(
            match_deny_rules(&deny, "bash", "echo $(rm -rf x)", root),
            Some("Bash(rm:*)")
        );

        assert!(matches_tool_rule_in_cwd(
            "Edit(./src/**)",
            "str_replace",
            "/repo/src/lib.rs",
            Path::new("/repo")
        ));
        assert!(!matches_tool_rule_in_cwd(
            "Edit(./src/**)",
            "str_replace",
            "/repo/tests/lib.rs",
            Path::new("/repo")
        ));
        assert!(matches_tool_rule("Grep(foo*)", "search", "foobar"));
        assert!(matches_tool_rule("Glob(*.rs)", "find_files", "main.rs"));
        assert!(matches_tool_rule("WebSearch", "web_search", "rust"));
        assert!(matches_tool_rule("mcp__gh__get", "mcp__gh__get", "issue1"));
        assert!(!matches_tool_rule("Read(./src/**)", "read_file", ""));
    }

    #[test]
    fn git_and_system_destructive_edge_cases() {
        for c in [
            "git push --force-with-lease origin main",
            "git push origin +main",
            "git push --delete origin feat",
            "git switch --discard-changes main",
            "git filter-branch --all",
            "git update-ref -d refs/heads/old",
            "git reflog expire --expire=now --all",
            "git gc --prune=now",
            "mv foo /",
            "mv foo ~",
            "rsync --delete a/ b/",
            "crontab -r",
            "chown -R user:group /tmp/x",
            "chroot /mnt rm -rf /tmp/x",
            "sg docker 'rm -rf ~'",
            "busybox rm -rf ~",
            "env --split-string=rm -rf ~",
            "env -Srm -rf ~",
            "env -u PATH rm -rf ~",
        ] {
            let a = analyze_command(c);
            assert!(a.ask, "expected ask=true for {c:?}: {a:?}");
            assert!(!a.destructive.is_empty(), "expected destructive for {c:?}");
        }
    }

    #[test]
    fn nesting_depth_and_redirect_unknowns() {
        let mut nested = "echo ok".to_string();
        for _ in 0..14 {
            nested = format!("bash -c {}", serde_json::to_string(&nested).unwrap());
        }
        let a = analyze_command(&nested);
        assert!(a.ask);
        assert!(a
            .unknown
            .iter()
            .any(|u| u.contains("nesting is too deep")));

        let redir = analyze_command("sh < script.sh");
        assert!(redir.ask);
        assert!(redir
            .unknown
            .iter()
            .any(|u| u.contains("reads a script from a file redirect")));
    }

    #[test]
    fn shell_analysis_serde_roundtrip() {
        let a = analyze_command("sudo curl https://example.com && rm -rf /tmp/x");
        let json = serde_json::to_string(&a).unwrap();
        let back: ShellAnalysis = serde_json::from_str(&json).unwrap();
        assert_eq!(a, back);
        assert!(back.ask);
        assert!(!back.destructive.is_empty());
        assert!(!back.network.is_empty());
        assert!(!back.privileged.is_empty());
    }
}
